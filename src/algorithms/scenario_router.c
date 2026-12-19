/**
 * scenario_router.c — Lane-level graph routing engine.
 *
 * Implements A* search over a directed graph of lane segments.
 * Supports successor, left-neighbor, and right-neighbor edges.
 *
 * ALGORITHM_REFACTOR_PLAN §7: 路由层 → 车道级图搜索
 *
 * 失败语义（2026-12-18 ⑮第二块收口）：
 *   - lane id 域 [0, ROUTER_MAX_LANES) 唯一，域外/重复/端点
 *     不存在的边一律显式拒绝（旧实现 A* 按 id 直接索引定长
 *     数组，id>=8192 或负数即堆越界读写）；
 *   - A* decrease-key 用 lazy deletion，陈旧堆条目跳过，
 *     启发式按最小代价/距离比缩放保证 admissible（真最优）；
 *   - 路径超 ROUTER_MAX_PATH 返回 -2，不截断冒充成功；
 *   - JSON 建图波4统一口径：硬失败（图满/OOM/重复 id/合成截断/
 *     解析失败）返回 -1 应弃图；不完整（无 id/坏 id lane、非法
 *     数值回退、length_m 不一致、自环等跳过项）返回 -2，有效
 *     子集可部分使用但须显式处理；指向图外的 successor 是
 *     route 过滤合法形态，只计数日志。硬失败优先于不完整。
 */

#define _POSIX_C_SOURCE 200809L  /* strdup（严格 -std=c11 下声明） */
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

/* Simple array-based binary heap priority queue.
 * 容量由调用方保证：lazy deletion 下每次 g 改善 push 一条，
 * push 总数 <= 1 + 边松弛次数 <= 1 + ROUTER_MAX_EDGES，
 * 堆按此分配；push 失败必须向上传播，不许静默丢节点。 */
#define ASTAR_HEAP_CAP (ROUTER_MAX_EDGES + 1)
static int pq_push(AstarNode* heap, int* size, int lane_id, double g, double f) {
    if (*size >= ASTAR_HEAP_CAP) return -1;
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

/* ── Admissible heuristic ─────────────────────────────────────
 * 中心欧氏距离本身不 admissible：后继边代价=源 lane 长度，
 * 目标 lane 很长时中心距可超过边代价，A* 会关掉次优目标。
 * 按全图最小「边代价 / 两端中心距」比缩放（三角不等式保证
 * h(n) <= 真实剩余代价）；存在 0 代价长跳边时比为 0，退化
 * 为 Dijkstra，仍真最优。调用方保证 id 在域内且 lane 存在。 */
static double lane_center_dist(const RouterLane* a, const RouterLane* b) {
    double dx = (b->start_x + b->end_x - a->start_x - a->end_x) * 0.5;
    double dy = (b->start_y + b->end_y - a->start_y - a->end_y) * 0.5;
    return hypot(dx, dy);
}

static double heuristic(const RouterGraph* g, int from_id, int to_id,
                        double scale) {
    if (scale <= 0.0) return 0.0;
    int fi = g->lane_index[from_id];
    int ti = g->lane_index[to_id];
    if (fi < 0 || ti < 0) return 0.0;
    return scale * lane_center_dist(&g->lanes[fi], &g->lanes[ti]);
}

static int lane_exists(const RouterGraph* g, int id) {
    return g && g->lane_index && id >= 0 && id < ROUTER_MAX_LANES &&
           g->lane_index[id] >= 0;
}

/* ══════════════════════════════════════════════════════════════ */
/*  Public API                                                    */
/* ══════════════════════════════════════════════════════════════ */

void router_graph_init(RouterGraph* g) {
    if (!g) return;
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
    if (!g || !g->lanes || !g->lane_index) return -1;
    /* id 域 + 唯一性：域外 id 在 A* 定长数组上即越界，重复 id
     * 使 lane_index/g_score 两条 lane 共用一格互相冒充。 */
    if (id < 0 || id >= ROUTER_MAX_LANES) return -1;
    if (g->lane_index[id] >= 0) return -1;
    if (!isfinite(start_x) || !isfinite(end_x) ||
        !isfinite(start_y) || !isfinite(end_y)) return -1;
    if (!isfinite(speed_limit) || speed_limit < 0.0) return -1;
    /* lane_idx 域 [0, ROUTER_MAX_LANE_IDX]（⑮；⑨ 的负 idx 域
     * 与 JSON index>=0 口径冲突，取严）：JSON index 可达
     * INT_MIN，邻边 abs 差有符号溢出 UB。 */
    if (lane_idx < 0 || lane_idx > ROUTER_MAX_LANE_IDX) return -1;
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
    if (!isfinite(l->length)) return -1;  /* 坐标极端差溢出，不写入 */
    g->lane_index[id] = g->lane_count;
    g->lane_count++;
    return 0;
}

int router_add_edge(RouterGraph* g, int from_id, int to_id, int type) {
    if (!g || !g->edges) return -1;
    if (type < 0 || type > 2) return -1;
    /* 端点必须已存在：域外/幻影端点在 A* 扩张时即越界索引
     * 或生成无几何幻影节点，先加 lane 再加边是既有调用序。 */
    if (!lane_exists(g, from_id) || !lane_exists(g, to_id)) return -1;
    if (g->edge_count >= ROUTER_MAX_EDGES) return -1;
    RouterEdge* e = &g->edges[g->edge_count++];
    e->from_id = from_id;
    e->to_id = to_id;
    e->type = type;
    e->cost = 0.0;  /* build_topology 赋值；未赋值时 0 代价合法 */
    return 0;
}

int router_build_topology(RouterGraph* g, double lane_change_penalty) {
    if (!g || !g->lanes || !g->edges) return -1;
    if (!isfinite(lane_change_penalty) || lane_change_penalty < 0.0)
        return -1;  /* 负/NaN 代价破坏 A* 最优性，不改图 */
    /* First pass: assign costs to existing edges */
    for (int i = 0; i < g->edge_count; i++) {
        RouterEdge* e = &g->edges[i];
        /* 源 lane 长度（add_edge 已保证端点存在；查不到说明
         * 调用方直接改了结构体，显式失败不给 0 代价幻影边） */
        if (!lane_exists(g, e->from_id) || !lane_exists(g, e->to_id))
            return -1;
        double len = g->lanes[g->lane_index[e->from_id]].length;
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
                    if (g->edge_count >= ROUTER_MAX_EDGES) return -1; /* 边表满：拓扑只建一部分，显式失败 */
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
                if (g->edge_count >= ROUTER_MAX_EDGES) return -1; /* 边表满：拓扑只建一部分，显式失败 */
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
                if (g->edge_count >= ROUTER_MAX_EDGES) return -1; /* 边表满：拓扑只建一部分，显式失败 */
                RouterEdge* e = &g->edges[g->edge_count++];
                e->from_id = g->lanes[b].id;
                e->to_id = g->lanes[a].id;
                e->type = rev_type;
                e->cost = lane_change_penalty;
            }
        }
    }
    return 0;
}

int router_astar(const RouterGraph* g, int from_id, int to_id, RouterPath* path) {
    if (!g || !path) return -1;
    /* 失败一律 count=0（⑮）：域外 id 也不留旧路径冒充。 */
    path->count = 0;
    path->total_cost = 0.0;
    /* g_score/parent are indexed by lane id: an out-of-domain
     * id was an OOB write, not a clean "no route" (⑨ R7). */
    if (from_id < 0 || from_id >= ROUTER_MAX_LANES ||
        to_id < 0 || to_id >= ROUTER_MAX_LANES)
        return -1;
    if (!g->lanes || !g->edges || !g->lane_index) return -1;
    /* 起终点必须在 id 域内且真实存在：旧实现 from==to 直接报
     * 成功（不存在的 lane 也算到达）、域外 id 直接索引定长
     * 数组堆越界。 */
    if (!lane_exists(g, from_id) || !lane_exists(g, to_id)) return -1;

    if (from_id == to_id) {
        path->lane_ids[0] = from_id;
        path->count = 1;
        return 0;
    }

    /* 边代价全图校验 + admissible 缩放比：负/NaN 代价使 A*
     * 最优性不成立，显式失败不产次优/幻影路径。 */
    double h_scale = 1.0;
    for (int ei = 0; ei < g->edge_count; ei++) {
        const RouterEdge* e = &g->edges[ei];
        if (!isfinite(e->cost) || e->cost < 0.0) return -1;
        if (!lane_exists(g, e->from_id) || !lane_exists(g, e->to_id))
            return -1;
        double d = lane_center_dist(&g->lanes[g->lane_index[e->from_id]],
                                    &g->lanes[g->lane_index[e->to_id]]);
        if (d > 0.0) {
            double ratio = e->cost / d;
            if (ratio < h_scale) h_scale = ratio;
        }
    }

    /* 堆分配：完整 city_grid 8192 lane 时栈上数组会超 ~250KB；
     * lazy deletion 下堆容量按 push 上界 1+边数分配。 */
    AstarNode* open_set = (AstarNode*)calloc((size_t)ASTAR_HEAP_CAP, sizeof(AstarNode));
    double* g_score = (double*)malloc((size_t)ROUTER_MAX_LANES * sizeof(double));
    int* parent = (int*)malloc((size_t)ROUTER_MAX_LANES * sizeof(int));
    if (!open_set || !g_score || !parent) {
        free(open_set); free(g_score); free(parent);
        return -1;
    }
    for (int i = 0; i < ROUTER_MAX_LANES; i++) {
        g_score[i] = INFINITY;  /* 哨兵须为 inf：有限大代价路径（>1e15）不得假报无路 */
        parent[i] = -1;
    }

    /* Closed set（1KB，栈上即可） */
    uint64_t closed_set[CLOSED_SIZE];
    closed_set_init(closed_set);

    int open_size = 0;
    g_score[from_id] = 0.0;
    if (pq_push(open_set, &open_size, from_id, 0.0,
                heuristic(g, from_id, to_id, h_scale)) != 0) {
        free(open_set); free(g_score); free(parent);
        return -1;
    }

    int rc = -1;
    while (open_size > 0) {
        int current;
        double cur_g;
        if (pq_pop(open_set, &open_size, &current, &cur_g) != 0) break;
        if (current < 0 || current >= ROUTER_MAX_LANES) continue;  /* 防御 */
        /* 陈旧条目（decrease-key 前的旧 g）与已关闭节点跳过：
         * 旧实现 in_open 阻止二次 push 且扩张用堆里陈旧 cur_g，
         * 先贵后廉的节点以贵代价扩张并关闭，路径次优。 */
        if (closed_set_has(closed_set, current)) continue;
        if (cur_g > g_score[current]) continue;
        closed_set_add(closed_set, current);

        if (current == to_id) {
            /* 先数完整链长：超 ROUTER_MAX_PATH 显式 -2，
             * 不截断成丢起点的半截路径冒充成功。 */
            int len = 0;
            for (int node = current; node >= 0; node = parent[node]) {
                len++;
                if (len > ROUTER_MAX_LANES) break;  /* parent 环防御 */
            }
            if (len > ROUTER_MAX_PATH) {
                rc = -2;
                break;
            }
            int node = current;
            for (int i = len - 1; i >= 0; i--) {
                path->lane_ids[i] = node;
                node = parent[node];
            }
            path->count = len;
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
            if (!isfinite(tentative_g)) continue;  /* 代价和溢出 inf：不可达处理，不写 inf g_score */
            if (tentative_g >= g_score[neighbor]) continue;

            g_score[neighbor] = tentative_g;
            parent[neighbor] = current;
            double h = heuristic(g, neighbor, to_id, h_scale);
            if (pq_push(open_set, &open_size, neighbor,
                        tentative_g, tentative_g + h) != 0) {
                /* 堆满不许静默丢节点（旧实现忽略 pq_push 失败，
                 * 节点永久丢失却可能报无路/次优）。容量已按
                 * push 上界分配，此处只作防御。 */
                free(open_set); free(g_score); free(parent);
                path->count = 0;
                path->total_cost = 0.0;
                return -1;
            }
        }
    }

    free(open_set);
    free(g_score);
    free(parent);
    if (rc != 0) {
        path->count = 0;
        path->total_cost = 0.0;
    }
    return rc;  /* 0=完整最优路径, -1=无路/非法, -2=路径超长 */
}

int router_lane_at(const RouterGraph* g, int road_id, int lane_idx, double x) {
    if (!g || !g->lanes || !isfinite(x)) return -1;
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
    if (!m->items[m->count].key) return -1;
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
/* 合成上限与图容量对齐：旧 2048 是合成实现细节冒充地图能力
 * 边界，>1024 边无 lanes[] 的合法大地图整体 -1 落 fallback，
 * 而图装得下 ROUTER_MAX_LANES（city_grid 5200 lane 已知形态）。
 * 合成 lane 最终仍受 add_lane 的图容量/重复 id 校验兜底。 */
#define ROUTER_SYNTH_MAX ROUTER_MAX_LANES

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

/* 子分配全查：任一 cJSON 创建/挂载失败返回 NULL 由调用方
 * 传播 -1。旧实现只查 CreateObject，OOM 时 lane 缺 id 被
 * Pass1 按 skipped 跳过 rc=0、或空 lanes[] 残图冒充完整。
 * 所有权：Add* 成功即转移（本地指针置 NULL），失败仍归本
 * 函数，fail 路径逐个 Delete 非 NULL 者，不双重释放。 */
static cJSON* router_make_lane(int edge_id, int index, int direction,
                               cJSON* nodes) {
    /* ⑨ 全折线 centerline（反向 lane 逆序），lane 代价即折线长，
     * 不用端点+length_m（闭环端点距 0 免费穿越、length_m 劫持
     * 代价）；⑮ 子分配全查：任一创建/挂载失败返回 NULL 由调用
     * 方传播硬失败，OOM 不冒充完整图。所有权：Add* 成功即转移
     * （本地指针置 NULL），fail 路径逐个 Delete 非 NULL 者。 */
    char id[64];
    snprintf(id, sizeof id, "%d.lane.%d", edge_id, direction > 0 ? index : index + 100);
    cJSON* lane = cJSON_CreateObject();
    cJSON* cl = cJSON_CreateArray();
    cJSON* succ = cJSON_CreateArray();
    if (!lane || !cl || !succ) goto fail;
    if (!cJSON_AddStringToObject(lane, "id", id)) goto fail;
    if (!cJSON_AddNumberToObject(lane, "index", index)) goto fail;
    if (!cJSON_AddNumberToObject(lane, "direction", direction)) goto fail;
    {
        int nn = cJSON_GetArraySize(nodes);
        for (int i = 0; i < nn; i++) {
            int src = direction > 0 ? i : nn - 1 - i;
            cJSON* pt = cJSON_Duplicate(cJSON_GetArrayItem(nodes, src), 1);
            if (!pt || !cJSON_AddItemToArray(cl, pt)) {
                cJSON_Delete(pt);
                goto fail;
            }
        }
    }
    if (!cJSON_AddItemToObject(lane, "centerline", cl)) goto fail;
    cl = NULL;
    if (!cJSON_AddItemToObject(lane, "successors", succ)) goto fail;
    succ = NULL;
    return lane;
fail:
    cJSON_Delete(lane);
    cJSON_Delete(cl);
    cJSON_Delete(succ);
    return NULL;
}

/** 没有 lanes[] 的边，用端点把相接的边连成车道后继。已有 lanes[] 的地图不动。
 * @return 0=完整；-2=有跳过项（lanes 数/nodes/edge id 非法），
 *         合成子集可用；-1=硬失败（合成超上限/OOM/建 lane
 *         失败），旧实现静默截断仍 rc=0 报完整图。 */
static int router_fill_endpoint_lanes(cJSON* rn) {
    cJSON* jedges = cJSON_GetObjectItemCaseSensitive(rn, "edges");
    if (!cJSON_IsArray(jedges)) return 0;  /* 主构建器随后显式 -1 */

    RouterSynthLane* synth = (RouterSynthLane*)calloc(ROUTER_SYNTH_MAX, sizeof *synth);
    if (!synth) return -1;
    int incomplete = 0;
    int ns = 0;
    int n_edges = cJSON_GetArraySize(jedges);
    for (int ei = 0; ei < n_edges; ei++) {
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
        if (ns + n_fwd + n_rev > ROUTER_SYNTH_MAX) {
            fprintf(stderr, "router: endpoint synth lanes exceed %d cap "
                            "(edge %d) — partial graph refused\n",
                    ROUTER_SYNTH_MAX, ei);
            free(synth);
            return -1;
        }
        cJSON* arr = cJSON_CreateArray();
        if (!arr) { free(synth); return -1; }
        for (int i = 1; i <= n_fwd; i++) {
            cJSON* lane = router_make_lane(edge_id, i, 1, jnodes);
            if (!lane || !cJSON_AddItemToArray(arr, lane)) {
                cJSON_Delete(lane); cJSON_Delete(arr); free(synth); return -1;
            }
            synth[ns].successors = cJSON_GetObjectItemCaseSensitive(lane, "successors");
            snprintf(synth[ns].id, sizeof synth[ns].id, "%d.lane.%d", edge_id, i);
            synth[ns].dir = 1;
            synth[ns].sx = x0; synth[ns].sy = y0;
            synth[ns].ex = x1; synth[ns].ey = y1;
            ns++;
        }
        for (int i = 1; i <= n_rev; i++) {
            cJSON* lane = router_make_lane(edge_id, i, -1, jnodes);
            if (!lane || !cJSON_AddItemToArray(arr, lane)) {
                cJSON_Delete(lane); cJSON_Delete(arr); free(synth); return -1;
            }
            synth[ns].successors = cJSON_GetObjectItemCaseSensitive(lane, "successors");
            snprintf(synth[ns].id, sizeof synth[ns].id, "%d.lane.%d", edge_id, i + 100);
            synth[ns].dir = -1;
            synth[ns].sx = x1; synth[ns].sy = y1;
            synth[ns].ex = x0; synth[ns].ey = y0;
            ns++;
        }
        cJSON_DeleteItemFromObject(edge, "lanes");
        if (!cJSON_AddItemToObject(edge, "lanes", arr)) {
            cJSON_Delete(arr); free(synth); return -1;
        }
    }
    /* 合成超上限已在逐边预检硬失败 -1，不再静默截断。 */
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
            cJSON* js = cJSON_CreateString(synth[b].id);
            if (!js || !cJSON_AddItemToArray(synth[a].successors, js)) {
                cJSON_Delete(js);
                free(synth);
                return -1;
            }
        }
    }
    free(synth);
    return incomplete ? -2 : 0;
}

int router_build_from_map_json(RouterGraph* g, const char* road_net_json,
                               double lane_change_penalty, int* out_lane_count) {
    if (out_lane_count) *out_lane_count = 0;
    if (!g || !g->lanes || !g->edges || !g->lane_index || !road_net_json)
        return -1;
    if (!isfinite(lane_change_penalty) || lane_change_penalty < 0.0)
        return -1;

    cJSON* rn = cJSON_Parse(road_net_json);
    if (!rn) return -1;
    int incomplete = 0;   /* 不完整计数（跳过/未采纳项，-2） */
    {
        int fill_rc = router_fill_endpoint_lanes(rn);
        if (fill_rc == -1) { cJSON_Delete(rn); return -1; }  /* 硬失败 */
        if (fill_rc == -2) incomplete++;
    }
    cJSON* jedges = cJSON_GetObjectItemCaseSensitive(rn, "edges");
    if (!cJSON_IsArray(jedges)) { cJSON_Delete(rn); return -1; }

    RouterStrIdMap strmap = {0};
    int n_edges = cJSON_GetArraySize(jedges);
    int lane_count = 0;
    int build_rc = 0;
    int succ_outside = 0;  /* route 过滤图外 successor（合法） */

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
                /* 无 id lane 无法被 successors 引用，跳过即不完整。 */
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
                /* 重复 lane id（含别名 001/1）：successors 指向
                 * 哪条不确定，数据损坏硬失败 -1（⑮），不让后
                 * 注册者静默顶替/错挂（⑨ 别名对账保留）。 */
                LOG_WARN("router", "duplicate lane id '%s' — build failed",
                         jname->valuestring);
                build_rc = -1; goto done;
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
            if (jidx && !json_int_range(jidx, 0, ROUTER_MAX_LANE_IDX, &idx)) {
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

            /* 重复 id 已在上方 canon 对账硬失败，此处防御复查。 */
            if (strid_map_find(&strmap, canon_id) >= 0) {
                build_rc = -1; goto done;
            }
            int lane_id = g->lane_count;
            if (router_add_lane_xy(g, lane_id, sx, ex, sy, ey,
                                   idx, road_id, speed) != 0) {
                /* 图已满/几何非法：硬失败 -1，不报假完整。 */
                LOG_WARN("router", "lane graph full or lane rejected at "
                         "%d lanes — build failed", g->lane_count);
                build_rc = -1; goto done;
            }
            {
                RouterLane* added = &g->lanes[g->lane_index[lane_id]];
                if (lane_len > added->length) added->length = lane_len;
            }
            if (strid_map_add(&strmap, canon_id, lane_id) != 0) {
                build_rc = -1; goto done;  /* OOM 硬失败 */
            }
            lane_count++;
        }
    }

    /* Pass 2：显式 successors（type=0）。
     * 按 lane 字符串 id（canon）对齐 graph_id，不按 seq 顺序：
     * Pass1 跳过无 id/坏 id lane 后 seq 与图 id 错位，旧实现会
     * 把后续 successors 全部连到别的 lane 上。 */
    /* Zero-length lanes (junction stubs in stock OSM maps) stay
     * traversable at ~0 cost -- real geometry; counted/logged so
     * free traversal is visible, not silent (⑨ R8). */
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
            if (graph_id < 0) continue;  /* Pass1 未注册（跳过项） */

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
                        /* 指向图外 road（route 过滤）合法，只计数；
                         * loader 是悬空 successor 的权威校验方。 */
                        succ_outside++;
                        continue;
                    }
                    if (tid == graph_id) {
                        incomplete++;  /* 自环不是连通性 */
                        continue;
                    }
                    if (router_add_edge(g, graph_id, tid, 0) != 0) {
                        build_rc = -1; goto done;  /* 边表满硬失败 */
                    }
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
            long long didx = (long long)la->lane_idx -
                             (long long)lb->lane_idx;
            if (didx != 1 && didx != -1) continue;
            /* 同方向相邻双向；a/b 是 lanes[] 下标，add_edge 收
             * lane id（⑮），边表满硬失败不静默丢边。 */
            if (router_add_edge(g, la->id, lb->id, 1) != 0 ||
                router_add_edge(g, lb->id, la->id, 2) != 0) {
                build_rc = -1; goto done;
            }
        }
    }

    /* 赋边代价：后继 = 源 lane 长度；邻边 = lane_change_penalty */
    for (int i = 0; i < g->edge_count; i++) {
        RouterEdge* e = &g->edges[i];
        if (e->type == 0) {
            e->cost = g->lanes[g->lane_index[e->from_id]].length;
        } else {
            e->cost = lane_change_penalty;
        }
    }

done:
    strid_map_free(&strmap);
    cJSON_Delete(rn);
    if (out_lane_count) *out_lane_count = lane_count;
    if (build_rc != 0) return build_rc;  /* 硬失败优先 */
    if (incomplete > 0) {
        LOG_WARN("router", "graph build INCOMPLETE: %d issue(s), %d lane(s), "
                 "%d edge(s)", incomplete, lane_count, g->edge_count);
        return -2;
    }
    return 0;
}

int router_lane_id_in_road(const RouterGraph* g, int road_id, int direction,
                           int lane_idx) {
    if (!g || !g->lanes) return -1;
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
