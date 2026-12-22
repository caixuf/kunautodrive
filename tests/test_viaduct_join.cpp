#include "route_join_policy.h"
#include "road_network.h"
#include "route.h"

#include <cjson/cJSON.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

static int g_fails = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL %s\n", msg);                           \
            ++g_fails;                                                        \
        }                                                                     \
    } while (0)

static std::string read_file(const std::string& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static cJSON* edge_by_id(cJSON* edges, int id) {
    cJSON* e = nullptr;
    cJSON_ArrayForEach(e, edges) {
        cJSON* jid = cJSON_GetObjectItemCaseSensitive(e, "id");
        if (cJSON_IsNumber(jid) && (int)jid->valuedouble == id) return e;
    }
    return nullptr;
}

static bool node_xy(cJSON* nodes, int index, double& x, double& y) {
    int n = cJSON_GetArraySize(nodes);
    if (index < 0) index = n - 1;
    if (index < 0 || index >= n) return false;
    cJSON* p = cJSON_GetArrayItem(nodes, index);
    if (!cJSON_IsArray(p) || cJSON_GetArraySize(p) < 2) return false;
    x = cJSON_GetArrayItem(p, 0)->valuedouble;
    y = cJSON_GetArrayItem(p, 1)->valuedouble;
    return true;
}

/* 折线弧长与 s 处点/航向（span 端点对账用；xodr Hermite 弧长与折线
 * 弦长差 <0.1%，断言容差按米级给）。 */
static double polyline_len(cJSON* nodes) {
    double total = 0.0, px = 0.0, py = 0.0;
    bool first = true;
    cJSON* pt = nullptr;
    cJSON_ArrayForEach(pt, nodes) {
        double x = cJSON_GetArrayItem(pt, 0)->valuedouble;
        double y = cJSON_GetArrayItem(pt, 1)->valuedouble;
        if (!first) total += std::hypot(x - px, y - py);
        px = x; py = y; first = false;
    }
    return total;
}

static bool polyline_at_s(cJSON* nodes, double s, double& x, double& y,
                          double& h) {
    double acc = 0.0, px = 0.0, py = 0.0;
    bool first = true;
    cJSON* pt = nullptr;
    cJSON_ArrayForEach(pt, nodes) {
        double bx = cJSON_GetArrayItem(pt, 0)->valuedouble;
        double by = cJSON_GetArrayItem(pt, 1)->valuedouble;
        if (!first) {
            double seg = std::hypot(bx - px, by - py);
            if (s <= acc + seg) {
                double t = seg > 1e-9 ? (s - acc) / seg : 0.0;
                x = px + (bx - px) * t;
                y = py + (by - py) * t;
                h = std::atan2(by - py, bx - px);
                return true;
            }
            acc += seg;
        }
        px = bx; py = by; first = false;
    }
    x = px; y = py; h = 0.0;
    return true;
}

static void test_scenario_and_route(const std::string& root) {
    const std::string scenario = root + "/scenarios/park_to_park_city.json";
    cJSON* doc = cJSON_Parse(read_file(scenario).c_str());
    CHECK(doc != nullptr, "scenario json parses");
    if (!doc) return;
    cJSON* td = cJSON_GetObjectItemCaseSensitive(doc, "traffic_density");
    cJSON* cpk = cJSON_GetObjectItemCaseSensitive(td, "cars_per_km");
    cJSON* cap = cJSON_GetObjectItemCaseSensitive(td, "max_npcs");
    CHECK(cJSON_IsNumber(cpk) && (int)cpk->valuedouble == 10, "cars_per_km is 10");
    CHECK(cJSON_IsNumber(cap) && (int)cap->valuedouble == 15, "max_npcs is 15");

    cJSON* rn = cJSON_GetObjectItemCaseSensitive(doc, "road_network");
    cJSON* edges = cJSON_GetObjectItemCaseSensitive(rn, "edges");
    cJSON* ramp = edge_by_id(edges, 4);
    cJSON* via = edge_by_id(edges, 5);
    cJSON* exit_ramp = edge_by_id(edges, 6);
    CHECK(ramp && via && exit_ramp, "edges 4, 5 and 6 exist");
    /* 高架中段拓扑（2026-12-22）：主线贯通两端出画，假存根必须不存在。 */
    CHECK(edge_by_id(edges, 50) == nullptr && edge_by_id(edges, 60) == nullptr,
          "viaduct widen/narrow stubs are gone");
    cJSON* wg = cJSON_GetObjectItemCaseSensitive(rn, "world_gen");
    cJSON* overrides = wg ? cJSON_GetObjectItemCaseSensitive(wg, "edge_overrides")
                          : nullptr;
    bool stub_override = false;
    cJSON* ov = nullptr;
    cJSON_ArrayForEach(ov, overrides) {
        cJSON* name = cJSON_GetObjectItemCaseSensitive(ov, "edge");
        if (cJSON_IsString(name) &&
            (std::string(name->valuestring) == "viaduct_west_widen" ||
             std::string(name->valuestring) == "viaduct_east_narrow"))
            stub_override = true;
    }
    CHECK(!stub_override, "world_gen has no stub edge_overrides");
    if (!ramp || !via || !exit_ramp) {
        cJSON_Delete(doc);
        return;
    }
    cJSON* lanes = cJSON_GetObjectItemCaseSensitive(via, "lanes");
    cJSON* oneway = cJSON_GetObjectItemCaseSensitive(via, "oneway");
    cJSON* accel = cJSON_GetObjectItemCaseSensitive(ramp, "accel_length_m");
    CHECK(cJSON_IsNumber(lanes) && (int)lanes->valuedouble == 8, "viaduct has 8 lanes");
    CHECK(cJSON_IsBool(oneway) && !cJSON_IsTrue(oneway), "viaduct is two-way");
    /* CJJ129-2009 主线 80km/h 单车道：加速 160m、减速 80m（+渐变 50m
     * 由平行段余量承担）。出口匝道只留 decel，防前端误读 accel。 */
    CHECK(cJSON_IsNumber(accel) && accel->valuedouble >= 155.0 && accel->valuedouble <= 165.0,
          "on-ramp accel lane is 160 m (CJJ129-2009)");
    cJSON* decel = cJSON_GetObjectItemCaseSensitive(exit_ramp, "decel_length_m");
    CHECK(cJSON_IsNumber(decel) && decel->valuedouble >= 75.0 && decel->valuedouble <= 85.0,
          "off-ramp decel lane is 80 m (CJJ129-2009)");
    CHECK(cJSON_GetObjectItemCaseSensitive(exit_ramp, "accel_length_m") == nullptr,
          "off-ramp carries no accel_length_m");

    cJSON* rn_nodes = cJSON_GetObjectItemCaseSensitive(ramp, "nodes");
    cJSON* vn_nodes = cJSON_GetObjectItemCaseSensitive(via, "nodes");
    cJSON* en_nodes = cJSON_GetObjectItemCaseSensitive(exit_ramp, "nodes");

    /* 主线贯通：长 >=1900m，两端出画（西 x<=950、东 x>=2850），节点
     * 间距 <=55m（回旋线式采样，无折线拐点长直段），全程 z=9。 */
    const double via_len = polyline_len(vn_nodes);
    double fx, fy, lx, ly;
    CHECK(node_xy(vn_nodes, 0, fx, fy) && node_xy(vn_nodes, -1, lx, ly),
          "viaduct endpoints");
    std::printf("viaduct len=%.1f from (%.0f,%.0f) to (%.0f,%.0f)\n",
                via_len, fx, fy, lx, ly);
    CHECK(via_len >= 1900.0, "through mainline is at least 1900 m");
    CHECK(fx <= 950.0 && lx >= 2850.0, "mainline ends leave the frame");
    {
        double px = 0.0, py = 0.0, max_gap = 0.0;
        bool first = true, z_ok = true;
        cJSON* pt = nullptr;
        cJSON_ArrayForEach(pt, vn_nodes) {
            double x = cJSON_GetArrayItem(pt, 0)->valuedouble;
            double y = cJSON_GetArrayItem(pt, 1)->valuedouble;
            double z = cJSON_GetArrayItem(pt, 2)->valuedouble;
            if (std::fabs(z - 9.0) > 1e-6) z_ok = false;
            if (!first) max_gap = std::max(max_gap, std::hypot(x - px, y - py));
            px = x; py = y; first = false;
        }
        CHECK(z_ok, "mainline stays at z=9");
        CHECK(max_gap <= 55.0, "mainline nodes sampled every <=55 m");
    }

    /* route_chain 中段 span：ego 只走汇入完成点->分流点。 */
    cJSON* chain = cJSON_GetObjectItemCaseSensitive(rn, "route_chain");
    double span_s0 = -1.0, span_s1 = -1.0;
    cJSON* elem = nullptr;
    cJSON_ArrayForEach(elem, chain) {
        if (!cJSON_IsObject(elem)) continue;
        cJSON* jid = cJSON_GetObjectItemCaseSensitive(elem, "id");
        if (cJSON_IsNumber(jid) && (int)jid->valuedouble == 5) {
            cJSON* js0 = cJSON_GetObjectItemCaseSensitive(elem, "s0");
            cJSON* js1 = cJSON_GetObjectItemCaseSensitive(elem, "s1");
            if (cJSON_IsNumber(js0)) span_s0 = js0->valuedouble;
            if (cJSON_IsNumber(js1)) span_s1 = js1->valuedouble;
        }
    }
    CHECK(span_s0 > 600.0 && span_s1 > span_s0 &&
              via_len - span_s1 >= 700.0,
          "ego span is mid-mainline (>=600 m west, >=700 m east through)");
    std::printf("span s0=%.2f s1=%.2f len=%.2f\n", span_s0, span_s1,
                span_s1 - span_s0);

    /* 汇入鼻端（匝道平行段起点 x=1620）西侧主线 >=600m。 */
    {
        double acc = 0.0, px = 0.0, py = 0.0, nose_s = -1.0;
        bool first = true;
        cJSON* pt = nullptr;
        cJSON_ArrayForEach(pt, vn_nodes) {
            double x = cJSON_GetArrayItem(pt, 0)->valuedouble;
            double y = cJSON_GetArrayItem(pt, 1)->valuedouble;
            if (!first) acc += std::hypot(x - px, y - py);
            if (nose_s < 0.0 && x >= 1620.0) nose_s = acc;
            px = x; py = y; first = false;
        }
        CHECK(nose_s >= 600.0, ">=600 m of mainline west of the merge nose");
    }

    /* span 两端与匝道端点 beside join（gap ~10.5m 横向台阶，无虚拟桥）。 */
    double rx, ry, px2, py2;
    CHECK(node_xy(rn_nodes, -1, rx, ry) && node_xy(rn_nodes, -2, px2, py2),
          "ramp end");
    double mx, my, mh;
    CHECK(polyline_at_s(vn_nodes, span_s0, mx, my, mh), "span start point");
    const double gap = std::hypot(rx - mx, ry - my);
    const double rh = std::atan2(ry - py2, rx - px2);
    const double along = (rx - mx) * std::cos(mh) + (ry - my) * std::sin(mh);
    const double dh = flowengine::heading_delta_abs(rh, mh);
    std::printf("merge ramp end (%.2f,%.2f) span start (%.2f,%.2f) gap=%.2f "
                "along=%.2f dh=%.3f\n", rx, ry, mx, my, gap, along, dh);
    CHECK(ry < my, "ramp end is south of the viaduct centerline");
    CHECK(flowengine::beside_accel_join(gap, dh, along),
          "east on-ramp join is a beside-lane join at span start");

    double ex, ey, ex2, ey2;
    CHECK(node_xy(en_nodes, 0, ex, ey) && node_xy(en_nodes, 1, ex2, ey2),
          "exit ramp start");
    double dx, dy, dh_main;
    CHECK(polyline_at_s(vn_nodes, span_s1, dx, dy, dh_main), "span end point");
    const double dgap = std::hypot(ex - dx, ey - dy);
    const double eh = std::atan2(ey2 - ey, ex2 - ex);
    const double dalong = (ex - dx) * std::cos(eh) + (ey - dy) * std::sin(eh);
    const double ddh = flowengine::heading_delta_abs(eh, dh_main);
    std::printf("diverge exit start (%.2f,%.2f) span end (%.2f,%.2f) gap=%.2f "
                "along=%.2f dh=%.3f\n", ex, ey, dx, dy, dgap, dalong, ddh);
    CHECK(flowengine::beside_accel_join(dgap, ddh, dalong),
          "off-ramp diverge is a beside-lane join at span end");

    /* 主线贯通车流：东行/西行各 >=2 辆 actor，东行不占最外侧汇入车道。 */
    {
        cJSON* actors = cJSON_GetObjectItemCaseSensitive(doc, "actors");
        int east = 0, west = 0;
        bool east_blocks_merge = false;
        cJSON* a = nullptr;
        cJSON_ArrayForEach(a, actors) {
            cJSON* seg = cJSON_GetObjectItemCaseSensitive(a, "segment_id");
            cJSON* vx = cJSON_GetObjectItemCaseSensitive(a, "vx");
            cJSON* lat = cJSON_GetObjectItemCaseSensitive(a, "l");
            if (!cJSON_IsNumber(seg) || (int)seg->valuedouble != 5 ||
                !cJSON_IsNumber(vx))
                continue;
            if (vx->valuedouble > 0.0) {
                east++;
                if (cJSON_IsNumber(lat) && lat->valuedouble < -11.0)
                    east_blocks_merge = true;
            } else if (vx->valuedouble < 0.0) {
                west++;
            }
        }
        std::printf("mainline through actors east=%d west=%d\n", east, west);
        CHECK(east >= 2 && west >= 2, "through traffic both directions");
        CHECK(!east_blocks_merge, "eastbound through traffic keeps merge lane clear");
    }

    // 生成物落到真实构建目录：写死 <root>/build 会让非 build 命名的构建
    // 目录（或干净 worktree）因目录不存在而写文件失败。
#ifdef FLOW_BINARY_DIR
    const std::string xodr = std::string(FLOW_BINARY_DIR) + "/park_to_park_join.xodr";
#else
    const std::string xodr = root + "/build/park_to_park_join.xodr";
#endif
    const std::string cmd = "python3 " + root + "/tools/json_to_xodr.py " + scenario +
                            " -o " + xodr;
    CHECK(std::system(cmd.c_str()) == 0, "json_to_xodr writes the scenario");

    flowsim::FlowRoadNetwork roads;
    CHECK(roads.load(xodr), "esmini loads the generated xodr");
    /* 分流匝道下降段 lane-1 与 lane0 高程一致（ego/NPC z 与 invariant
     * road_z 同源，防浮空误报）。 */
    {
        flowsim::WorldPos w_lane, w_ref;
        CHECK(roads.frenet_to_world(6, -1, 280.0, 0.0, w_lane), "ramp lane-1 pose");
        CHECK(roads.frenet_to_world(6, 0, 280.0, -1.75, w_ref), "ramp ref pose");
        std::printf("ramp s280 z lane-1=%.2f ref=%.2f xy=(%.1f,%.1f)/(%.1f,%.1f)\n",
                    w_lane.z, w_ref.z, w_lane.x, w_lane.y, w_ref.x, w_ref.y);
        CHECK(w_lane.z < 8.5 && std::fabs(w_lane.z - w_ref.z) < 0.05,
              "ramp descending elevation consistent lane vs ref");
    }
    if (roads.loaded()) {
        flowsim::RouteChainItem items[3] = {
            {4, -1.0, -1.0}, {5, span_s0, span_s1}, {6, -1.0, -1.0}};
        flowsim::Route route;
        CHECK(route.build_from_chain(roads, items, 3),
              "route builds ramp -> mainline span -> exit ramp");
        int i4 = route.index_of(4);
        int i5 = route.index_of(5);
        int i6 = route.index_of(6);
        CHECK(i4 >= 0 && i5 == i4 + 1 && i6 == i5 + 1,
              "span follows ramp and precedes exit with no segment between");
        if (i5 >= 0) {
            CHECK(std::fabs(route.seg(i5).s0 - span_s0) < 0.01,
                  "span seg s0 is the merge point");
            CHECK(std::fabs(route.seg(i5).length - (span_s1 - span_s0)) < 0.01,
                  "span seg length is merge->diverge only");
        }
        bool virtual_between = false;
        for (int i = 0; i < route.count(); ++i) {
            if (route.seg(i).is_virtual) virtual_between = true;
        }
        CHECK(!virtual_between,
              "no virtual bridge at merge/diverge beside joins");
        CHECK(roads.drivable_lane_count(5, span_s0 + 1.0) == 8,
              "loaded viaduct has 8 drivable lanes at span");
        CHECK(roads.drivable_lane_count(5, 100.0) == 8,
              "loaded viaduct has 8 drivable lanes west of span");
        const auto ramp_lanes = roads.drivable_lane_ids(4, 1.0);
        bool ramp_pos = false, ramp_neg = false;
        for (int lid : ramp_lanes) {
            if (lid > 0) ramp_pos = true;
            if (lid < 0) ramp_neg = true;
        }
        CHECK(!ramp_pos && ramp_neg, "on-ramp is one-way: no opposing lane (ramps never run two-way)");
        const double via_v = roads.speed_limit(5, -1, span_s0 + 1.0, 0.0);
        const double ramp_v = roads.speed_limit(4, -1, 1.0, 0.0);
        std::printf("posted ramp=%.2f viaduct=%.2f\n", ramp_v, via_v);
        CHECK(std::fabs(via_v - 15.5) < 0.2, "viaduct honors the authored 15.5 m/s");
        CHECK(std::fabs(ramp_v - 15.0) < 0.2, "ramp honors the authored 15.0 m/s");
    }
    cJSON_Delete(doc);
}

static void test_align_ref_path_step() {
    double x1[6] = {1605.0, 1612.5, 1620.0, 1620.0, 1628.0, 1636.0};
    double y1[6] = {237.65, 237.70, 237.75, 250.00, 250.00, 250.00};
    CHECK(flowengine::align_ref_path_step(x1, y1, 6, 1610.0, 236.0),
          "aligns parallel step when ego is on pre-jump ramp");
    CHECK(std::fabs(y1[3] - 237.75) < 1e-6 && std::fabs(y1[5] - 237.75) < 1e-6,
          "post-jump points shifted down to pre-jump ramp height");

    double x2[6] = {1605.0, 1612.5, 1620.0, 1620.0, 1628.0, 1636.0};
    double y2[6] = {237.65, 237.70, 237.75, 250.00, 250.00, 250.00};
    CHECK(flowengine::align_ref_path_step(x2, y2, 6, 1625.0, 237.75),
          "aligns parallel step when ego is on post-jump viaduct");
    CHECK(std::fabs(y2[0] - 249.90) < 1e-6 && std::fabs(y2[2] - 250.00) < 1e-6,
          "pre-jump points shifted up to viaduct centerline when ego is past the join");

    /* Parking-slot -> aisle hop is ~6.5m; it must not be treated as a
     * beside-lane join. The later 12.25m viaduct join is the real step. */
    double x3[8] = {100.0, 95.0, 95.0, 90.0, 85.0, 85.0, 80.0, 75.0};
    double y3[8] = {0.0, 0.0, 6.5, 6.5, 6.5, 18.75, 18.75, 18.75};
    CHECK(flowengine::align_ref_path_step(x3, y3, 8, 100.0, 0.0),
          "finds the real 12.25m join while ignoring the 6.5m slot hop");
    CHECK(std::fabs(y3[0]) < 1e-6 && std::fabs(y3[2] - 6.5) < 1e-6,
          "near side / slot hop is left untouched");
    CHECK(std::fabs(y3[5] - 6.5) < 1e-6 && std::fabs(y3[7] - 6.5) < 1e-6,
          "far side of the 12.25m join is shifted onto the near side");

    /* Return leg: the far side is aligned at the join, then blended back to
     * the real far-side lane over subsequent points instead of staying on
     * the entry carriageway (wrong-way) forever. */
    double x4[8] = {100.0, 95.0, 95.0, 90.0, 85.0, 85.0, 80.0, 75.0};
    double y4[8] = {0.0, 0.0, 6.5, 6.5, 6.5, 18.75, 18.75, 18.75};
    CHECK(flowengine::align_ref_path_step(x4, y4, 8, 100.0, 0.0, true),
          "return-leg join aligns and tapers");
    CHECK(std::fabs(y4[5] - 6.5) < 1e-6,
          "first far-side point is on the entry carriageway");
    CHECK(y4[6] > 6.5 && y4[6] < 18.75,
          "second far-side point blends toward the real lane");

    /* Return route: keep the far side aligned even after the ego crosses,
     * otherwise the path snaps back to the opposite carriageway. */
    double x5[6] = {1605.0, 1612.5, 1620.0, 1620.0, 1628.0, 1636.0};
    double y5[6] = {237.65, 237.70, 237.75, 250.00, 250.00, 250.00};
    CHECK(flowengine::align_ref_path_step(x5, y5, 6, 1625.0, 237.75,
                                          /*taper_far_side=*/false,
                                          /*force_far_side=*/true),
          "return-leg force-far alignment applies after the join");
    CHECK(std::fabs(y5[0] - 237.65) < 1e-6 && std::fabs(y5[2] - 237.75) < 1e-6 &&
          std::fabs(y5[5] - 237.75) < 1e-6,
          "force-far keeps the entry carriageway instead of snapping back");

    /* Ref path is sampled starting at ego route_s: as ego advances the join
     * slides to index 0<->1. The scan must still find it (k from 0) and shift
     * the future side; also record the lateral shift_d used to re-base lane
     * topology offsets. */
    double x6[6] = {1605.0, 1610.0, 1615.0, 1620.0, 1625.0, 1630.0};
    double y6[6] = {237.75, 250.00, 250.00, 250.00, 250.00, 250.00};
    double sd6[6] = {};
    CHECK(flowengine::align_ref_path_step(x6, y6, 6, 1610.0, 236.0,
                                          /*taper_far_side=*/false,
                                          /*force_far_side=*/false, sd6),
          "aligns join even when it sits at index 0<->1");
    CHECK(std::fabs(y6[1] - 237.75) < 1e-6 && std::fabs(y6[5] - 237.75) < 1e-6,
          "index-0 join shifts the far side onto the near side");
    CHECK(std::fabs(sd6[0]) < 1e-9 && std::fabs(sd6[1] + 12.25) < 1e-3 &&
          std::fabs(sd6[5] + 12.25) < 1e-3,
          "shift_d records far-side lateral translation in each point normal");

    /* jump_k==0 回归：旧实现无条件读 x[jump_k-1]=x[-1]（UB）。
     * 本用例与 x6 同走 k=0 路径，ASan/UBSan 下旧代码必报、
     * 修复后干净；普通构建断言行为不变（远侧对齐、近侧不动），
     * 且 ego 已越过接缝时 k=0 仍恒按远侧对齐不翻侧。 */
    double x7[5] = {1620.0, 1625.0, 1630.0, 1635.0, 1640.0};
    double y7[5] = {237.75, 250.00, 250.00, 250.00, 250.00};
    CHECK(flowengine::align_ref_path_step(x7, y7, 5, 1630.0, 250.0),
          "index-0 join aligns even when ego is past the join");
    CHECK(std::fabs(y7[0] - 237.75) < 1e-6 && std::fabs(y7[1] - 237.75) < 1e-6 &&
          std::fabs(y7[4] - 237.75) < 1e-6,
          "index-0 join never shifts the single near-side point");
}

int main() {
    test_scenario_and_route(FLOW_SOURCE_DIR);
    test_align_ref_path_step();
    if (g_fails) {
        std::fprintf(stderr, "FAIL viaduct join (%d)\n", g_fails);
        return 1;
    }
    std::printf("PASS viaduct join\n");
    return 0;
}
