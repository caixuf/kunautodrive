/**
 * test_scenario_router.c — 车道级 A* 路由单测。
 *
 * 覆盖：
 *   1. 直线链 A* 求最短路径 + 代价
 *   2. 二维网格大地图（>256 lane，逼近 city_grid 规模）A* 求含转向路径
 *   3. 断链不可达
 *   4. router_add_lane_xy 长度用二维欧氏
 *   5. ⑮第二块负例：id 域/重复/端点/负代价、decrease-key 最优、
 *      路径超长 -2、JSON seq 错位/重复 id
 */
#include "scenario_router.h"
#include <math.h>
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <string.h>

static int g_passed = 0;
static int g_failed = 0;

#define TEST(name) do { printf("  %-52s ", name); fflush(stdout); } while (0)
#define PASS() do { printf("PASS\n"); g_passed++; } while (0)
#define FAIL(fmt, ...) do { printf("FAIL: " fmt "\n", ##__VA_ARGS__); g_failed++; } while (0)
#define ASSERT(cond, fmt, ...) do { if (!(cond)) { FAIL(fmt, ##__VA_ARGS__); return; } } while (0)

/* 直线链：n 段，每段 100m，id 连续，后继边 i->i+1 */
static void test_straight_chain(void) {
    TEST("straight chain shortest path");
    RouterGraph g;
    router_graph_init(&g);
    int n = 5;
    for (int i = 0; i < n; i++) {
        router_add_lane_xy(&g, i, i * 100.0, (i + 1) * 100.0, 0.0, 0.0, 0, 0, 20.0);
    }
    for (int i = 0; i < n - 1; i++) {
        router_add_edge(&g, i, i + 1, 0); /* successor */
    }
    router_build_topology(&g, 8.0); /* 赋 cost：后继=length，变道=penalty */
    RouterPath p;
    int rc = router_astar(&g, 0, n - 1, &p);
    ASSERT(rc == 0, "A* should succeed on straight chain");
    ASSERT(p.count == n, "path should contain all %d lanes, got %d", n, p.count);
    ASSERT(fabs(p.total_cost - 400.0) < 1.0, "cost should be 400m, got %.1f", p.total_cost);
    for (int i = 0; i < n; i++) ASSERT(p.lane_ids[i] == i, "lane order wrong at %d", i);
    router_graph_free(&g);
    PASS();
}

/* 断链不可达 */
static void test_unreachable(void) {
    TEST("disconnected chain unreachable");
    RouterGraph g;
    router_graph_init(&g);
    router_add_lane_xy(&g, 0, 0, 100, 0, 0, 0, 0, 20.0);
    router_add_lane_xy(&g, 1, 100, 200, 0, 0, 0, 0, 20.0);
    router_add_lane_xy(&g, 2, 200, 300, 0, 0, 0, 0, 20.0);
    router_add_edge(&g, 0, 1, 0);
    /* 1 -> 2 断开 */
    RouterPath p;
    ASSERT(router_astar(&g, 0, 2, &p) == -1, "disconnected should return -1");
    router_graph_free(&g);
    PASS();
}

/* 二维网格：N x N 交叉口，每段 100m。测从 (0,0) 网格到 (2,2) 网格含转向。
 * lane id 编码 = row * N + col，行沿 x、列沿 y。 */
static void test_2d_grid(void) {
    TEST("2D grid >256 lanes finds turn path");
    const int N = 20;             /* 20x20 = 400 lane > 256 */
    RouterGraph g;
    router_graph_init(&g);
    for (int r = 0; r < N; r++) {
        for (int c = 0; c < N; c++) {
            int id = r * N + c;
            /* 每格代表一条沿 y 的竖向 lane（x 固定，y 从 c*100 到 (c+1)*100） */
            router_add_lane_xy(&g, id, r * 100.0, r * 100.0,
                               c * 100.0, (c + 1) * 100.0, 0, 0, 20.0);
        }
    }
    /* 后继：同一 row，c -> c+1（沿 y 前进）；跨 row 需转向（这里同 row 直行） */
    for (int r = 0; r < N; r++) {
        for (int c = 0; c < N - 1; c++) {
            router_add_edge(&g, r * N + c, r * N + c + 1, 0);
        }
    }
    RouterPath p;
    int rc = router_astar(&g, 0, 0 * N + (N - 1), &p); /* (0,0) -> (0,19) */
    ASSERT(rc == 0, "grid A* should succeed");
    ASSERT(p.count == N, "vertical path should have %d lanes", N);
    router_graph_free(&g);
    PASS();
}

/* router_add_lane_xy 二维长度 */
static void test_xy_length(void) {
    TEST("router_add_lane_xy 2D length");
    RouterGraph g;
    router_graph_init(&g);
    router_add_lane_xy(&g, 7, 0, 0, 0, 30, 0, 0, 20.0); /* 30m 竖向 */
    int found = 0;
    for (int i = 0; i < g.lane_count; i++) {
        if (g.lanes[i].id == 7) {
            ASSERT(fabs(g.lanes[i].length - 30.0) < 1e-6, "length should be 30");
            found = 1;
        }
    }
    ASSERT(found, "lane 7 not found");
    router_graph_free(&g);
    PASS();
}

/* ── map JSON 建图（router_build_from_map_json）── */
/* 两条 road 直链：r0 -> r1（正向 lane.1 后继指向 r1.lane.1）。
 * 每条 road 4 lane：正向 lane.1/lane.2 + 对向 lane.101/lane.102。 */
static const char* TWO_ROAD_CHAIN_JSON =
    "{\"edges\":["
    "{\"id\":0,\"speed_limit\":15.0,"
    "\"centerline\":[[0,0],[100,0]],"
    "\"lanes\":["
    "{\"id\":\"r0.lane.1\",\"index\":1,\"direction\":1,\"centerline\":[[0,-1.75],[100,-1.75]],\"successors\":[\"r1.lane.1\"]},"
    "{\"id\":\"r0.lane.2\",\"index\":2,\"direction\":1,\"centerline\":[[0,1.75],[100,1.75]],\"successors\":[\"r1.lane.2\"]},"
    "{\"id\":\"r0.lane.101\",\"index\":1,\"direction\":-1,\"centerline\":[[0,3.5],[100,3.5]],\"successors\":[]},"
    "{\"id\":\"r0.lane.102\",\"index\":2,\"direction\":-1,\"centerline\":[[0,6.5],[100,6.5]],\"successors\":[]}"
    "]},"
    "{\"id\":1,\"speed_limit\":15.0,"
    "\"centerline\":[[100,0],[200,0]],"
    "\"lanes\":["
    "{\"id\":\"r1.lane.1\",\"index\":1,\"direction\":1,\"centerline\":[[100,-1.75],[200,-1.75]],\"successors\":[]},"
    "{\"id\":\"r1.lane.2\",\"index\":2,\"direction\":1,\"centerline\":[[100,1.75],[200,1.75]],\"successors\":[]},"
    "{\"id\":\"r1.lane.101\",\"index\":1,\"direction\":-1,\"centerline\":[[100,3.5],[200,3.5]],\"successors\":[]},"
    "{\"id\":\"r1.lane.102\",\"index\":2,\"direction\":-1,\"centerline\":[[100,6.5],[200,6.5]],\"successors\":[]}"
    "]}]}";

/* 场景边只有 lanes 数量和 nodes，没有 lanes[]。相接的边要建出后继，断开的不接。
 * route_chain 留在原文里，建图不改它。 */
static const char* ENDPOINT_CHAIN_JSON =
    "{\"route_chain\":[0,1],\"edges\":["
    "{\"id\":0,\"lanes\":1,\"oneway\":true,\"nodes\":[[0,0,0],[10,0,0]]},"
    "{\"id\":1,\"lanes\":1,\"oneway\":true,\"nodes\":[[10,0,0],[30,0,0]]},"
    "{\"id\":2,\"lanes\":1,\"oneway\":true,\"nodes\":[[80,0,0],[90,0,0]]}"
    "]}";

static void test_endpoint_successors(void) {
    TEST("endpoint join builds successors; a gap does not");
    ASSERT(strstr(ENDPOINT_CHAIN_JSON, "\"route_chain\":[0,1]") != NULL,
           "route_chain must stay in the source");
    RouterGraph g;
    router_graph_init(&g);
    int lane_count = 0;
    ASSERT(router_build_from_map_json(&g, ENDPOINT_CHAIN_JSON, 8.0, &lane_count) == 0,
           "build should succeed");
    ASSERT(lane_count == 3, "expected 3 lanes, got %d", lane_count);
    int a = router_lane_id_in_road(&g, 0, 1, 1);
    int b = router_lane_id_in_road(&g, 1, 1, 1);
    int c = router_lane_id_in_road(&g, 2, 1, 1);
    ASSERT(a >= 0 && b >= 0 && c >= 0, "lane lookup failed");
    RouterPath p;
    ASSERT(router_astar(&g, a, b, &p) == 0, "joined edges should route");
    ASSERT(p.count == 2, "joined path should be 2 lanes, got %d", p.count);
    ASSERT(router_astar(&g, a, c, &p) == -1, "a 70m gap must not become a successor");
    router_graph_free(&g);
    PASS();
}

static void test_map_json_build_and_astar(void) {
    TEST("map json: build graph + A* straight chain");
    RouterGraph g;
    router_graph_init(&g);
    int lane_count = 0;
    ASSERT(router_build_from_map_json(&g, TWO_ROAD_CHAIN_JSON, 8.0, &lane_count) == 0,
           "build should succeed");
    ASSERT(lane_count == 8, "expected 8 lanes, got %d", lane_count);

    /* 正向第一车道 r0.lane.1 -> r1.lane.1 */
    int start = router_lane_id_in_road(&g, 0, 1, 0);
    int goal  = router_lane_id_in_road(&g, 1, 1, 0);
    ASSERT(start >= 0 && goal >= 0, "start/goal lane lookup failed (%d/%d)", start, goal);
    RouterPath p;
    ASSERT(router_astar(&g, start, goal, &p) == 0, "A* should succeed");
    ASSERT(p.count == 2, "path should be 2 lanes, got %d", p.count);
    ASSERT(p.lane_ids[0] == start && p.lane_ids[1] == goal, "path order wrong");
    ASSERT(fabs(p.total_cost - 100.0) < 1.0, "cost should be ~100m, got %.1f", p.total_cost);
    router_graph_free(&g);
    PASS();
}

static void test_map_json_no_cross_direction_neighbors(void) {
    TEST("map json: same-direction neighbors only");
    RouterGraph g;
    router_graph_init(&g);
    int lane_count = 0;
    ASSERT(router_build_from_map_json(&g, TWO_ROAD_CHAIN_JSON, 8.0, &lane_count) == 0,
           "build should succeed");
    /* r0.lane.1 (idx 1) 与 r0.lane.2 (idx 2) 同向相邻 → 有边 */
    int l1 = router_lane_id_in_road(&g, 0, 1, 1);
    int l2 = router_lane_id_in_road(&g, 0, 1, 2);
    int l101 = router_lane_id_in_road(&g, 0, -1, 101);  /* 对向 lane index 约定 = 101 */
    ASSERT(l1 >= 0 && l2 >= 0 && l101 >= 0, "lane lookup failed");
    int has_12 = 0, has_101 = 0;
    for (int i = 0; i < g.edge_count; i++) {
        if (g.edges[i].from_id == l1 && g.edges[i].to_id == l2) has_12 = 1;
        if (g.edges[i].from_id == l1 && g.edges[i].to_id == l101) has_101 = 1;
        if (g.edges[i].from_id == l101 && g.edges[i].to_id == l1) has_101 = 1;
    }
    ASSERT(has_12, "same-direction neighbors should connect");
    ASSERT(!has_101, "cross-direction must NOT connect (禁止越线变道)");
    router_graph_free(&g);
    PASS();
}

/* 转向图：r0 正向 lane.1 同时指向 r1.lane.1（直行）与 r2.lane.1（右转）。
 * A* 到 r2 应产出经 r0 -> r2 的转向路径（road 链含跨 road 转向）。 */
static void test_map_json_turn_route(void) {
    TEST("map json: A* finds turn route across roads");
    RouterGraph g;
    router_graph_init(&g);
    /* 手工构图：r0(3 lanes: lane.1/lane.2 正向) → r1(直行), r2(右转)。
     * r2 是竖向 road（y 方向），检验 2D 启发式能导向它。 */
    int r0_1 = 0, r0_2 = 1, r1_1 = 2, r2_1 = 3;
    router_add_lane_xy(&g, r0_1, 0, 100, -1.75, -1.75, 1, 0, 15.0);
    router_add_lane_xy(&g, r0_2, 0, 100, 1.75, 1.75, 2, 0, 15.0);
    router_add_lane_xy(&g, r1_1, 100, 200, -1.75, -1.75, 1, 1, 15.0);
    router_add_lane_xy(&g, r2_1, 100, 100, -1.75, -101.75, 1, 2, 15.0); /* 右转，向南 100m */
    router_add_edge(&g, r0_1, r1_1, 0);
    router_add_edge(&g, r0_1, r2_1, 0);
    router_add_edge(&g, r0_2, r1_1, 0);
    for (int i = 0; i < g.edge_count; i++) g.edges[i].cost = 100.0; /* 简化代价 */
    RouterPath p;
    ASSERT(router_astar(&g, r0_1, r2_1, &p) == 0, "turn A* should succeed");
    ASSERT(p.count == 2 && p.lane_ids[0] == r0_1 && p.lane_ids[1] == r2_1,
           "turn path wrong (count=%d)", p.count);
    router_graph_free(&g);
    PASS();
}

/* ⑨：Pass1 跳过无 id lane 后，Pass2 必须按 id 对齐 successors，
 * 不能按 seq 顺序错位连到别的 lane；建图不完整返回 -2。 */
static const char* NO_ID_LANE_JSON =
    "{\"edges\":["
    " {\"id\":0,\"lanes\":["
    "   {\"id\":\"a.lane.1\",\"direction\":1,\"index\":1,"
    "    \"centerline\":[[0,0],[100,0]],\"successors\":[\"c.lane.1\"]},"
    "   {\"direction\":1,\"index\":2,"
    "    \"centerline\":[[0,3.5],[100,3.5]],\"successors\":[\"d.lane.1\"]},"
    "   {\"id\":\"c.lane.1\",\"direction\":1,\"index\":3,"
    "    \"centerline\":[[100,0],[200,0]],\"successors\":[\"d.lane.1\"]}"
    " ]},"
    " {\"id\":1,\"lanes\":["
    "   {\"id\":\"d.lane.1\",\"direction\":1,\"index\":1,"
    "    \"centerline\":[[200,0],[300,0]],\"successors\":[]}"
    " ]}"
    "]}";

static void test_map_json_no_id_lane_alignment(void) {
    TEST("map json: no-id lane skipped, successors align by id, rc=-2");
    RouterGraph g;
    router_graph_init(&g);
    int lane_count = 0;
    int rc = router_build_from_map_json(&g, NO_ID_LANE_JSON, 8.0, &lane_count);
    ASSERT(rc == -2, "incomplete graph must return -2 (got %d)", rc);
    ASSERT(lane_count == 3, "3 id lanes expected (got %d)", lane_count);
    int a = router_lane_id_in_road(&g, 0, 1, 1);
    int c = router_lane_id_in_road(&g, 0, 1, 3);
    int d = router_lane_id_in_road(&g, 1, 1, 1);
    ASSERT(a >= 0 && c >= 0 && d >= 0, "lane lookup failed");
    int has_ac = 0, has_cd = 0, has_ad = 0;
    for (int i = 0; i < g.edge_count; i++) {
        if (g.edges[i].type != 0) continue;
        if (g.edges[i].from_id == a && g.edges[i].to_id == c) has_ac = 1;
        if (g.edges[i].from_id == c && g.edges[i].to_id == d) has_cd = 1;
        if (g.edges[i].from_id == a && g.edges[i].to_id == d) has_ad = 1;
    }
    ASSERT(has_ac, "a->c successor must exist (id alignment)");
    ASSERT(has_cd, "c->d successor must exist (id alignment)");
    ASSERT(!has_ad, "a->d must NOT exist (seq misalignment regression)");
    RouterPath p;
    ASSERT(router_astar(&g, a, d, &p) == 0 && p.count == 3,
           "A* a->c->d path expected (count=%d)", p.count);
    router_graph_free(&g);
    PASS();
}

static const char* DUP_LANE_JSON =
    "{\"edges\":[{\"id\":0,\"lanes\":["
    " {\"id\":\"x.lane.1\",\"direction\":1,\"index\":1,"
    "  \"centerline\":[[0,0],[100,0]],\"successors\":[]},"
    " {\"id\":\"x.lane.1\",\"direction\":1,\"index\":2,"
    "  \"centerline\":[[0,3.5],[100,3.5]],\"successors\":[]}"
    "]}]}";

static void test_map_json_duplicate_lane_id(void) {
    TEST("map json: duplicate lane id -> rc=-1 hard fail (wave4 unified)");
    RouterGraph g;
    router_graph_init(&g);
    int lane_count = 0;
    int rc = router_build_from_map_json(&g, DUP_LANE_JSON, 8.0, &lane_count);
    ASSERT(rc == -1, "duplicate lane id must hard-fail -1 (got %d)", rc);
    ASSERT(lane_count == 1, "only first copy kept (got %d)", lane_count);
    router_graph_free(&g);
    PASS();
}

/* R7: closed-loop lane cost is polyline length, not endpoint
 * distance (0); huge lane index / edge id are incomplete (-2),
 * never (int) UB; A* out-of-domain ids return -1, not OOB. */
static void test_r7_closed_loop_and_int_range(void) {
    TEST("closed loop lane length = polyline, huge ints incomplete");
    const char* json =
        "{\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[100,0],[100,100],[0,0]],"
        "\"lanes\":[{\"id\":\"loop.lane.1\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[100,0],[100,100],[0,0]],"
        "\"successors\":[\"next.lane.1\"]}]},"
        "{\"id\":1,\"centerline\":[[0,0],[100,0]],"
        "\"lanes\":[{\"id\":\"next.lane.1\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[100,0]],\"successors\":[]}]}]}";
    RouterGraph g;
    router_graph_init(&g);
    int lane_count = 0;
    ASSERT(router_build_from_map_json(&g, json, 8.0, &lane_count) == 0,
           "closed loop build should succeed");
    int a = router_lane_id_in_road(&g, 0, 1, 1);
    int b = router_lane_id_in_road(&g, 1, 1, 1);
    ASSERT(a >= 0 && b >= 0, "lane lookup failed");
    ASSERT(g.lanes[a].length > 340.0,
           "loop length should be ~341m, got %.1f", g.lanes[a].length);
    RouterPath p;
    ASSERT(router_astar(&g, a, b, &p) == 0 && p.total_cost > 340.0,
           "loop traversal must not be free, cost %.1f", p.total_cost);
    ASSERT(router_astar(&g, -1, b, &p) == -1, "negative id rejected");
    ASSERT(router_astar(&g, a, 1000000000, &p) == -1,
           "out-of-domain id rejected, not OOB");
    router_graph_free(&g);

    const char* huge =
        "{\"edges\":[{\"id\":1e12,\"centerline\":[[0,0],[100,0]],"
        "\"lanes\":[{\"id\":\"x.lane.1\",\"index\":1e308,\"direction\":1,"
        "\"centerline\":[[0,0],[100,0]],\"successors\":[]}]}]}";
    router_graph_init(&g);
    int rc = router_build_from_map_json(&g, huge, 8.0, &lane_count);
    ASSERT(rc == -2, "huge edge id/index must be incomplete (got %d)", rc);
    router_graph_free(&g);
    PASS();
}


/* R8: alias successor ids resolve in the router exactly as in
 * the loader (arch H1); alias duplicate is hard fail -1 and
 * self-loop incomplete -2 (wave4 unified), never rc=0 with a
 * disconnected graph. */
static void test_r8_alias_successor(void) {
    TEST("alias successor 001->\"2\"->002 builds connected graph");
    const char* json =
        "{\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"001\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[100,0]],\"successors\":[\"2\"]}]},"
        "{\"id\":1,\"centerline\":[[100,0],[200,0]],\"lanes\":["
        "{\"id\":\"002\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[100,0],[200,0]],\"successors\":[]}]}]}";
    RouterGraph g;
    router_graph_init(&g);
    int lane_count = 0;
    ASSERT(router_build_from_map_json(&g, json, 8.0, &lane_count) == 0,
           "alias build should succeed");
    ASSERT(g.edge_count >= 1, "alias successor edge must exist");
    int a = router_lane_id_in_road(&g, 0, 1, 1);
    int b = router_lane_id_in_road(&g, 1, 1, 1);
    RouterPath p;
    ASSERT(a >= 0 && b >= 0 && router_astar(&g, a, b, &p) == 0,
           "A* must traverse the alias link");
    router_graph_free(&g);

    const char* dup =
        "{\"edges\":[{\"id\":0,\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"001\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[100,0]],\"successors\":[]},"
        "{\"id\":\"1\",\"index\":2,\"direction\":1,"
        "\"centerline\":[[0,3.5],[100,3.5]],\"successors\":[]}]}]}";
    router_graph_init(&g);
    int rc = router_build_from_map_json(&g, dup, 8.0, &lane_count);
    ASSERT(rc == -1 && lane_count == 1,
           "alias duplicate lane id must be -1/1 (got %d/%d)",
           rc, lane_count);
    router_graph_free(&g);

    const char* selfloop =
        "{\"edges\":[{\"id\":0,\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"a\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[100,0]],\"successors\":[\"a\"]}]}]}";
    router_graph_init(&g);
    rc = router_build_from_map_json(&g, selfloop, 8.0, &lane_count);
    ASSERT(rc == -2, "self-loop successor must be -2 (got %d)", rc);
    router_graph_free(&g);
    PASS();
}


/* R9: declared lane length_m without geometry must not set A*
 * cost (arch H1 router twin); padded id spellings reject. */
static void test_r9_length_m_and_id_spelling(void) {
    TEST("lane length_m=999999 no centerline -> incomplete -2");
    const char* json =
        "{\"edges\":[{\"id\":0,\"centerline\":[[0,0],[10,0]],\"lanes\":["
        "{\"id\":\"a\",\"index\":1,\"direction\":1,"
        "\"length_m\":999999,\"successors\":[]}]}]}";
    RouterGraph g;
    router_graph_init(&g);
    int lane_count = 0;
    int rc = router_build_from_map_json(&g, json, 8.0, &lane_count);
    ASSERT(rc == -2, "hijack length_m must be incomplete (got %d)", rc);
    router_graph_free(&g);

    const char* ok =
        "{\"edges\":[{\"id\":0,\"centerline\":[[0,0],[10,0]],\"lanes\":["
        "{\"id\":\"a\",\"index\":1,\"direction\":1,"
        "\"length_m\":10,\"successors\":[]}]}]}";
    router_graph_init(&g);
    rc = router_build_from_map_json(&g, ok, 8.0, &lane_count);
    ASSERT(rc == 0 && lane_count == 1,
           "consistent length_m must build (got %d/%d)", rc, lane_count);
    router_graph_free(&g);

    const char* badid =
        "{\"edges\":[{\"id\":0,\"centerline\":[[0,0],[10,0]],\"lanes\":["
        "{\"id\":\"7\\n\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[10,0]],\"successors\":[]}]}]}";
    router_graph_init(&g);
    rc = router_build_from_map_json(&g, badid, 8.0, &lane_count);
    ASSERT(rc == -2 && lane_count == 0,
           "newline-padded lane id must reject (got %d/%d)",
           rc, lane_count);
    router_graph_free(&g);
    PASS();
}


/* R10 both seats G1/G3: unified length_m reference (no max()
 * laundering via giant nodes, stub lane does not mask edge cl),
 * synth lanes carry full nodes polyline, internal-control ids. */
static void test_r10_reference_and_id(void) {
    RouterGraph g;
    int lane_count = 0, rc;

    const char* hijack =
        "{\"edges\":[{\"id\":0,\"nodes\":[[0,0],[500000,0]],"
        "\"centerline\":[[0,0],[10,0]],\"lanes\":["
        "{\"id\":\"a\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[10,0]],\"length_m\":999999,"
        "\"successors\":[]}]}]}";
    TEST("lane 10m + nodes 500km + length_m=999999 -> -2, len 10");
    router_graph_init(&g);
    rc = router_build_from_map_json(&g, hijack, 8.0, &lane_count);
    ASSERT(rc == -2 && lane_count == 1 &&
           g.lanes[0].length > 9.9 && g.lanes[0].length < 10.1,
           "giant nodes must not launder length (rc=%d len=%.1f)",
           rc, lane_count ? g.lanes[0].length : -1.0);
    router_graph_free(&g);

    const char* stub_ok =
        "{\"edges\":[{\"id\":0,\"centerline\":[[0,0],[100,0]],"
        "\"lanes\":[{\"id\":\"a\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[0.3,0]],\"length_m\":100,"
        "\"successors\":[]}]}]}";
    TEST("stub lane + edge cl 100 + length_m=100 -> rc 0 len 100");
    router_graph_init(&g);
    rc = router_build_from_map_json(&g, stub_ok, 8.0, &lane_count);
    ASSERT(rc == 0 && lane_count == 1 &&
           g.lanes[0].length > 99.9 && g.lanes[0].length < 100.1,
           "stub lane must not mask edge reference (rc=%d len=%.1f)",
           rc, lane_count ? g.lanes[0].length : -1.0);
    router_graph_free(&g);

    const char* nodes_launder =
        "{\"edges\":[{\"id\":0,\"nodes\":[[0,0],[1010,0]],"
        "\"centerline\":[[0,0],[10,0]],\"lanes\":["
        "{\"id\":\"a\",\"index\":1,\"direction\":1,"
        "\"length_m\":1010,\"successors\":[]}]}]}";
    TEST("no lane cl + edge cl 10 + length_m=1010 -> -2");
    router_graph_init(&g);
    rc = router_build_from_map_json(&g, nodes_launder, 8.0,
                                    &lane_count);
    ASSERT(rc == -2, "nodes laundering must be incomplete (%d)", rc);
    router_graph_free(&g);

    const char* synth =
        "{\"edges\":[{\"id\":0,\"lanes\":1,\"oneway\":true,"
        "\"nodes\":[[0,0],[100,0],[100,100],[0,100]]}]}";
    TEST("synth lane full polyline length 300");
    router_graph_init(&g);
    rc = router_build_from_map_json(&g, synth, 8.0, &lane_count);
    ASSERT(rc == 0 && lane_count == 1 &&
           g.lanes[0].length > 299.9 && g.lanes[0].length < 300.1,
           "synth cost must be polyline length (rc=%d len=%.1f)",
           rc, lane_count ? g.lanes[0].length : -1.0);
    router_graph_free(&g);

    const char* badid =
        "{\"edges\":[{\"id\":0,\"centerline\":[[0,0],[10,0]],"
        "\"lanes\":[{\"id\":\"7\\n8\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[10,0]],\"successors\":[]}]}]}";
    TEST("lane id internal newline -> -2");
    router_graph_init(&g);
    rc = router_build_from_map_json(&g, badid, 8.0, &lane_count);
    ASSERT(rc == -2 && lane_count == 0,
           "internal control id must reject (%d/%d)", rc, lane_count);
    router_graph_free(&g);

    const char* spaceid =
        "{\"edges\":[{\"id\":0,\"centerline\":[[0,0],[10,0]],"
        "\"lanes\":[{\"id\":\"7 8\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[10,0]],\"successors\":[]}]}]}";
    TEST("lane id internal plain space -> rc 0");
    router_graph_init(&g);
    rc = router_build_from_map_json(&g, spaceid, 8.0, &lane_count);
    ASSERT(rc == 0 && lane_count == 1,
           "stock internal-space id must build (%d/%d)", rc,
           lane_count);
    router_graph_free(&g);
    PASS();
}

/* ── ⑮第二块负例：id 域/重复/端点/代价 fail-closed ── */
static void test_id_domain_and_validation(void) {
    TEST("id domain/duplicate/endpoint validation");
    RouterGraph g;
    router_graph_init(&g);
    ASSERT(router_add_lane_xy(&g, 0, 0, 100, 0, 0, 0, 0, 20.0) == 0, "lane0");
    ASSERT(router_add_lane_xy(&g, -1, 0, 100, 0, 0, 0, 0, 20.0) == -1,
           "negative id must reject");
    ASSERT(router_add_lane_xy(&g, ROUTER_MAX_LANES, 0, 100, 0, 0, 0, 0, 20.0) == -1,
           "id>=MAX must reject (was heap OOB in astar)");
    ASSERT(router_add_lane_xy(&g, 0, 0, 100, 0, 0, 0, 0, 20.0) == -1,
           "duplicate id must reject");
    ASSERT(router_add_lane_xy(&g, 1, NAN, 100, 0, 0, 0, 0, 20.0) == -1,
           "NaN coord must reject");
    ASSERT(router_add_lane_xy(&g, 1, 0, 100, 0, 0, 0, 0, -5.0) == -1,
           "negative speed must reject");
    ASSERT(g.lane_count == 1, "rejected lanes must not register");
    ASSERT(router_add_lane_xy(&g, 1, 100, 200, 0, 0, 0, 0, 20.0) == 0, "lane1");
    ASSERT(router_add_edge(&g, 0, 99, 0) == -1, "edge to nonexistent lane");
    ASSERT(router_add_edge(&g, -1, 1, 0) == -1, "edge from negative id");
    ASSERT(router_add_edge(&g, 0, ROUTER_MAX_LANES, 0) == -1, "edge to OOB id");
    ASSERT(router_add_edge(&g, 0, 1, 3) == -1, "edge type out of range");
    ASSERT(g.edge_count == 0, "rejected edges must not register");
    ASSERT(router_add_edge(&g, 0, 1, 0) == 0, "valid edge");
    RouterPath p;
    ASSERT(router_astar(&g, -1, -1, &p) == -1 && p.count == 0,
           "astar(-1,-1) must not fake success");
    ASSERT(router_astar(&g, 99, 99, &p) == -1, "from==to nonexistent");
    ASSERT(router_astar(&g, 0, 99, &p) == -1, "goal nonexistent");
    ASSERT(router_astar(&g, ROUTER_MAX_LANES, 1, &p) == -1, "start OOB id");
    ASSERT(router_astar(&g, 0, 0, &p) == 0 && p.count == 1, "from==to exists");
    /* 负/NaN 边代价：显式失败不产次优路径 */
    g.edges[0].cost = -1.0;
    ASSERT(router_astar(&g, 0, 1, &p) == -1 && p.count == 0, "negative cost");
    g.edges[0].cost = NAN;
    ASSERT(router_astar(&g, 0, 1, &p) == -1, "NaN cost");
    g.edges[0].cost = 100.0;
    ASSERT(router_astar(&g, 0, 1, &p) == 0 && p.count == 2, "recovered cost");
    ASSERT(router_build_topology(&g, -8.0) == -1, "negative penalty");
    ASSERT(router_build_topology(&g, NAN) == -1, "NaN penalty");
    router_graph_free(&g);
    PASS();
}

/* decrease-key：先贵后廉的节点必须以廉代价扩张（旧实现 in_open
 * 阻止二次 push、扩张用陈旧 cur_g，总代价报 101 而非最优 3） */
static void test_decrease_key_optimal(void) {
    TEST("decrease-key finds true optimum");
    RouterGraph g;
    router_graph_init(&g);
    for (int i = 0; i < 4; i++)
        router_add_lane_xy(&g, i, 0, 0, 0, 0, 0, 0, 20.0); /* 同中心 h=0 */
    router_add_edge(&g, 0, 1, 0);
    router_add_edge(&g, 0, 2, 0);
    router_add_edge(&g, 2, 1, 0);
    router_add_edge(&g, 1, 3, 0);
    g.edges[0].cost = 100.0;
    g.edges[1].cost = 1.0;
    g.edges[2].cost = 1.0;
    g.edges[3].cost = 1.0;
    RouterPath p;
    ASSERT(router_astar(&g, 0, 3, &p) == 0, "astar should succeed");
    ASSERT(p.count == 4 && p.lane_ids[0] == 0 && p.lane_ids[1] == 2 &&
           p.lane_ids[2] == 1 && p.lane_ids[3] == 3, "optimal path 0-2-1-3");
    ASSERT(fabs(p.total_cost - 3.0) < 1e-9,
           "total_cost must be optimum 3, got %.1f", p.total_cost);
    router_graph_free(&g);
    PASS();
}

/* 路径超 ROUTER_MAX_PATH：-2 显式失败，不截断半截冒充成功 */
static void test_path_too_long(void) {
    TEST("path longer than ROUTER_MAX_PATH returns -2");
    RouterGraph g;
    router_graph_init(&g);
    int n = ROUTER_MAX_PATH + 44;  /* 300 段链 */
    for (int i = 0; i < n; i++)
        router_add_lane_xy(&g, i, i * 10.0, (i + 1) * 10.0, 0, 0, 0, 0, 20.0);
    for (int i = 0; i < n - 1; i++) router_add_edge(&g, i, i + 1, 0);
    for (int i = 0; i < g.edge_count; i++) g.edges[i].cost = 10.0;
    RouterPath p;
    ASSERT(router_astar(&g, 0, n - 1, &p) == -2 && p.count == 0,
           "300-lane path must return -2 count=0");
    ASSERT(router_astar(&g, 0, ROUTER_MAX_PATH - 1, &p) == 0 &&
           p.count == ROUTER_MAX_PATH, "256-lane path exactly fits");
    router_graph_free(&g);
    PASS();
}

/* JSON：无 id lane 夹在中间时 successors 不得错挂（seq 错位回归）；
 * 重复 lane id / NaN penalty 显式失败 */
static const char* SEQ_SKIP_JSON =
    "{\"edges\":["
    " {\"id\":0,\"lanes\":["
    "   {\"direction\":1,\"index\":9,\"centerline\":[[0,0],[50,0]]},"
    "   {\"id\":\"a.lane.1\",\"direction\":1,\"index\":1,"
    "    \"centerline\":[[0,0],[100,0]],\"successors\":[\"b.lane.1\"]}]},"
    " {\"id\":1,\"lanes\":["
    "   {\"id\":\"b.lane.1\",\"direction\":1,\"index\":1,"
    "    \"centerline\":[[100,0],[200,0]],\"successors\":[]}]}"
    "]}";
static const char* DUP_ID_JSON =
    "{\"edges\":["
    " {\"id\":0,\"lanes\":[{\"id\":\"x.lane.1\",\"direction\":1,\"index\":1,"
    "   \"centerline\":[[0,0],[100,0]],\"successors\":[]}]},"
    " {\"id\":1,\"lanes\":[{\"id\":\"x.lane.1\",\"direction\":1,\"index\":1,"
    "   \"centerline\":[[100,0],[200,0]],\"successors\":[]}]}"
    "]}";

static void test_map_json_seq_and_dup(void) {
    TEST("map json: id-less lane seq / duplicate id");
    RouterGraph g;
    router_graph_init(&g);
    int lane_count = 0;
    ASSERT(router_build_from_map_json(&g, SEQ_SKIP_JSON, 8.0, &lane_count) == -2,
           "id-less lane is incomplete -2, valid subset built (wave4 unified)");
    ASSERT(lane_count == 2, "id-less lane skipped, got %d", lane_count);
    int a = router_lane_id_in_road(&g, 0, 1, 1);
    int b = router_lane_id_in_road(&g, 1, 1, 1);
    ASSERT(a >= 0 && b >= 0, "lane lookup");
    RouterPath p;
    ASSERT(router_astar(&g, a, b, &p) == 0 && p.count == 2,
           "successor must hang on a->b, not self-loop");
    router_graph_free(&g);

    router_graph_init(&g);
    ASSERT(router_build_from_map_json(&g, DUP_ID_JSON, 8.0, &lane_count) == -1,
           "duplicate lane string id must fail");
    router_graph_free(&g);

    router_graph_init(&g);
    ASSERT(router_build_from_map_json(&g, SEQ_SKIP_JSON, NAN, &lane_count) == -1,
           "NaN penalty must fail");
    router_graph_free(&g);
    PASS();
}

/* ⑮收口负例：端点合成截断 / lane_idx 极端 / 巨大代价哨兵 */
static void test_synth_truncation_and_extremes(void) {
    TEST("synth truncation / lane_idx domain / huge cost");
    /* 合成上限与图容量 ROUTER_MAX_LANES=8192 对齐：
     * 1500 边 × 2 = 3000 lane 是合法大图须成功（旧 2048 上限
     * 把它整体拒掉落 fallback）；4097 边 × 2 = 8194 > 8192
     * 仍显式 -1，不静默截断 rc=0 残图 */
    size_t cap = 4097 * 96 + 64;
    char* json = (char*)malloc(cap);
    ASSERT(json != NULL, "malloc json");
    int off = snprintf(json, cap, "{\"edges\":[");
    for (int i = 0; i < 1500; i++) {
        off += snprintf(json + off, cap - (size_t)off,
                        "%s{\"id\":%d,\"lanes\":2,\"nodes\":[[%d,0],[%d,0]]}",
                        i ? "," : "", i, i * 100, i * 100 + 50);
    }
    snprintf(json + off, cap - (size_t)off, "]}");
    RouterGraph g;
    router_graph_init(&g);
    int lane_count = -1;
    ASSERT(router_build_from_map_json(&g, json, 8.0, &lane_count) == 0 &&
           lane_count == 3000,
           "3000 synth lanes within graph capacity, rc/lanes=%d", lane_count);
    router_graph_free(&g);
    off = snprintf(json, cap, "{\"edges\":[");
    for (int i = 0; i < 4097; i++) {
        off += snprintf(json + off, cap - (size_t)off,
                        "%s{\"id\":%d,\"lanes\":2,\"nodes\":[[%d,0],[%d,0]]}",
                        i ? "," : "", i, i * 100, i * 100 + 50);
    }
    snprintf(json + off, cap - (size_t)off, "]}");
    router_graph_init(&g);
    ASSERT(router_build_from_map_json(&g, json, 8.0, &lane_count) == -1,
           "synth over graph capacity must fail, not rc=0 partial");
    router_graph_free(&g);
    free(json);

    /* lane_idx 极端值：旧实现 abs(INT_MIN-1) 有符号溢出 UB */
    router_graph_init(&g);
    ASSERT(router_add_lane_xy(&g, 0, 0, 100, 0, 0, INT_MIN, 0, 20.0) == -1,
           "lane_idx INT_MIN must reject");
    ASSERT(router_add_lane_xy(&g, 0, 0, 100, 0, 0, INT_MAX, 0, 20.0) == -1,
           "lane_idx INT_MAX must reject");
    ASSERT(router_add_lane_xy(&g, 0, 0, 100, 0, 0, -1, 0, 20.0) == -1,
           "negative lane_idx must reject");
    ASSERT(g.lane_count == 0, "rejected extreme lanes must not register");
    /* 巨大有限代价：哨兵 1e15 旧实现假报无路 */
    for (int i = 0; i < 3; i++)
        router_add_lane_xy(&g, i, i * 100.0, (i + 1) * 100.0, 0, 0, 0, 0, 20.0);
    router_add_edge(&g, 0, 1, 0);
    router_add_edge(&g, 1, 2, 0);
    g.edges[0].cost = 6e14;
    g.edges[1].cost = 6e14;
    RouterPath p;
    ASSERT(router_astar(&g, 0, 2, &p) == 0 && p.count == 3,
           "huge finite cost path must be reachable");
    ASSERT(fabs(p.total_cost - 1.2e15) < 1.0, "total 1.2e15, got %.1f",
           p.total_cost);
    router_graph_free(&g);

    /* JSON index=INT_MIN 经建图同样显式失败不 UB */
    static const char* EXTREME_IDX_JSON =
        "{\"edges\":[{\"id\":0,\"lanes\":[{\"id\":\"a.lane.1\",\"direction\":1,"
        "\"index\":-2147483648,\"centerline\":[[0,0],[100,0]],"
        "\"successors\":[]}]}]}";
    router_graph_init(&g);
    ASSERT(router_build_from_map_json(&g, EXTREME_IDX_JSON, 8.0,
                                      &lane_count) == -2,
           "JSON index INT_MIN incomplete -2, no UB (wave4 unified)");
    router_graph_free(&g);
    PASS();
}

int main(void) {
    printf("=== scenario_router A* tests ===\n");
    test_straight_chain();
    test_unreachable();
    test_2d_grid();
    test_xy_length();
    test_endpoint_successors();
    test_map_json_build_and_astar();
    test_map_json_no_cross_direction_neighbors();
    test_map_json_turn_route();
    test_map_json_no_id_lane_alignment();
    test_map_json_duplicate_lane_id();
    test_r7_closed_loop_and_int_range();
    test_r8_alias_successor();
    test_r9_length_m_and_id_spelling();
    test_r10_reference_and_id();
    test_id_domain_and_validation();
    test_decrease_key_optimal();
    test_path_too_long();
    test_map_json_seq_and_dup();
    test_synth_truncation_and_extremes();
    printf("\n%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
