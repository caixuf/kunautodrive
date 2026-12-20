/**
 * test_frenet_bridge.cpp — frenet_bridge 第一刀负例（⑮）
 * 入参校验、障碍上限不静默截断、无效 set 不留陈旧状态、
 * 正常参考线规划可用。仅 Eigen 在场时注册（CMake 守卫）。
 */
#include "frenet_bridge.h"

#include <cmath>
#include <cstdio>
#include <vector>

static int g_passed = 0, g_failed = 0;
#define TEST(name) printf("[TEST] %s\n", name)
#define ASSERT(cond, ...) do { \
    if (!(cond)) { printf("  FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); printf("\n"); g_failed++; return; } \
} while (0)
#define PASS() do { g_passed++; printf("  PASS\n"); } while (0)

static void make_straight_ref(std::vector<double>& wx,
                              std::vector<double>& wy) {
    wx.clear(); wy.clear();
    for (int i = 0; i <= 20; i++) {
        wx.push_back(i * 5.0);
        wy.push_back(0.0);
    }
}

static void test_create_validation(void) {
    TEST("frenet_create rejects invalid limits");
    ASSERT(frenet_create(NAN, 4.0) == nullptr, "NaN max_speed");
    ASSERT(frenet_create(20.0, NAN) == nullptr, "NaN max_accel");
    ASSERT(frenet_create(0.0, 4.0) == nullptr, "zero max_speed");
    ASSERT(frenet_create(-5.0, 4.0) == nullptr, "negative max_speed");
    ASSERT(frenet_create(20.0, -1.0) == nullptr, "negative max_accel");
    ASSERT(frenet_create(1e308, 4.0) == nullptr, "huge max_speed");
    FrenetHandle* fh = frenet_create(20.0, 4.0);
    ASSERT(fh != nullptr, "valid create");
    frenet_destroy(fh);
    frenet_destroy(nullptr);  /* NULL-safe */
    PASS();
}

static void test_reference_path_validation(void) {
    TEST("reference path validation, no stale path");
    FrenetHandle* fh = frenet_create(20.0, 4.0);
    ASSERT(fh != nullptr, "create");
    std::vector<double> wx, wy;
    make_straight_ref(wx, wy);
    double s[50], d[50], spd[50];
    ASSERT(frenet_plan(fh, 0, 0, 5, 8, s, d, spd, 50) == 0,
           "plan before path set fails");
    ASSERT(frenet_set_reference_path(fh, wx.data(), wy.data(),
                                     (int)wx.size()) == 0,
           "valid path accepted");
    int n = frenet_plan(fh, 0, 0, 5, 8, s, d, spd, 50);
    ASSERT(n >= 3, "straight plan ok, n=%d", n);
    for (int i = 0; i < n; i++)
        ASSERT(std::isfinite(s[i]) && std::isfinite(d[i]) &&
               std::isfinite(spd[i]) && spd[i] >= 0,
               "output point %d finite", i);
    /* 无效 set 不留陈旧路径：旧实现 n<3 静默保留旧路径照常规划 */
    ASSERT(frenet_set_reference_path(fh, wx.data(), wy.data(), 2) == -1,
           "n<3 rejected");
    ASSERT(frenet_plan(fh, 0, 0, 5, 8, s, d, spd, 50) == 0,
           "plan after invalid set fails closed, no stale path");
    ASSERT(frenet_set_reference_path(fh, nullptr, wy.data(), 10) == -1,
           "NULL wx rejected, no crash");
    std::vector<double> bad = wx;
    bad[3] = NAN;
    ASSERT(frenet_set_reference_path(fh, bad.data(), wy.data(),
                                     (int)bad.size()) == -1,
           "NaN waypoint rejected");
    std::vector<double> dup = wx;
    dup[4] = dup[3];
    std::vector<double> dupy = wy;
    ASSERT(frenet_set_reference_path(fh, dup.data(), dupy.data(),
                                     (int)dup.size()) == -1,
           "duplicate consecutive point rejected");
    /* 恢复合法路径后仍可用 */
    ASSERT(frenet_set_reference_path(fh, wx.data(), wy.data(),
                                     (int)wx.size()) == 0,
           "valid path restored");
    ASSERT(frenet_plan(fh, 0, 0, 5, 8, s, d, spd, 50) >= 3,
           "plan usable after recovery");
    frenet_destroy(fh);
    PASS();
}

static void test_obstacle_validation(void) {
    TEST("obstacle validation, no silent truncation past 32");
    FrenetHandle* fh = frenet_create(20.0, 4.0);
    ASSERT(fh != nullptr, "create");
    std::vector<double> wx, wy;
    make_straight_ref(wx, wy);
    ASSERT(frenet_set_reference_path(fh, wx.data(), wy.data(),
                                     (int)wx.size()) == 0, "path");
    double s[50], d[50], spd[50];

    /* 40 个障碍（旧静默截到 32）：现全接受并规划 */
    const int kN = 40;
    std::vector<double> ox(kN), oy(kN), ow(kN, 1.0), ol(kN, 1.0);
    for (int i = 0; i < kN; i++) {
        ox[i] = 30.0 + i * 2.0;
        oy[i] = (i % 2) ? 4.0 : -4.0;  /* 路侧，不挡中心 */
    }
    ASSERT(frenet_set_obstacles(fh, ox.data(), oy.data(), ow.data(),
                                ol.data(), kN) == 0,
           "40 obstacles accepted, not truncated");
    ASSERT(frenet_plan(fh, 0, 0, 5, 8, s, d, spd, 50) >= 3,
           "plan with 40 obstacles ok");

    /* 超上限显式拒绝 + plan fail-closed（不留陈旧障碍集） */
    const int kOver = FRENET_MAX_OBSTACLES + 1;
    std::vector<double> bx(kOver, 50.0), by(kOver, 4.0),
        bw(kOver, 1.0), bl(kOver, 1.0);
    ASSERT(frenet_set_obstacles(fh, bx.data(), by.data(), bw.data(),
                                bl.data(), kOver) == -1,
           "over-cap obstacles rejected explicitly");
    ASSERT(frenet_plan(fh, 0, 0, 5, 8, s, d, spd, 50) == 0,
           "plan after invalid obstacle set fails closed");

    /* 负宽度/NaN 位置/NULL 数组/负 n 全拒绝不崩 */
    double one_x = 30, one_y = 0, neg_w = -1, one_l = 2;
    ASSERT(frenet_set_obstacles(fh, &one_x, &one_y, &neg_w, &one_l, 1) == -1,
           "negative width rejected");
    double nan_x = NAN, one_w = 1;
    ASSERT(frenet_set_obstacles(fh, &nan_x, &one_y, &one_w, &one_l, 1) == -1,
           "NaN obstacle position rejected");
    ASSERT(frenet_set_obstacles(fh, nullptr, &one_y, &one_w, &one_l, 1) == -1,
           "NULL array with n>0 rejected");
    ASSERT(frenet_set_obstacles(fh, &one_x, &one_y, &one_w, &one_l, -1) == -1,
           "negative n rejected");
    double vx = 1.0;
    ASSERT(frenet_set_obstacles_v(fh, &one_x, &one_y, &one_w, &one_l,
                                  &vx, nullptr, 1) == -1,
           "exactly one velocity array NULL rejected");
    /* 清空障碍恢复可用 */
    ASSERT(frenet_set_obstacles(fh, nullptr, nullptr, nullptr,
                                nullptr, 0) == 0,
           "empty obstacle set accepted");
    ASSERT(frenet_plan(fh, 0, 0, 5, 8, s, d, spd, 50) >= 3,
           "plan usable after clearing obstacles");
    frenet_destroy(fh);
    PASS();
}

static void test_plan_input_validation(void) {
    TEST("plan input validation");
    FrenetHandle* fh = frenet_create(20.0, 4.0);
    ASSERT(fh != nullptr, "create");
    std::vector<double> wx, wy;
    make_straight_ref(wx, wy);
    ASSERT(frenet_set_reference_path(fh, wx.data(), wy.data(),
                                     (int)wx.size()) == 0, "path");
    double s[50], d[50], spd[50];
    ASSERT(frenet_plan(fh, NAN, 0, 5, 8, s, d, spd, 50) == 0, "NaN ego_s");
    ASSERT(frenet_plan(fh, 0, NAN, 5, 8, s, d, spd, 50) == 0, "NaN ego_d");
    /* ego_d 超采样走廊（±6m）：投影错误不得规划出收敛轨迹
     * 冒充成功（旧上限 1000m，d=999 照常出轨迹） */
    ASSERT(frenet_plan(fh, 0, 999, 5, 8, s, d, spd, 50) == 0,
           "ego_d=999 outside corridor rejected");
    ASSERT(frenet_plan(fh, 0, -7, 5, 8, s, d, spd, 50) == 0,
           "ego_d=-7 outside corridor rejected");
    ASSERT(frenet_plan(fh, 0, 0, NAN, 8, s, d, spd, 50) == 0, "NaN ego_speed");
    ASSERT(frenet_plan(fh, 0, 0, 5, NAN, s, d, spd, 50) == 0, "NaN target");
    ASSERT(frenet_plan(fh, 0, 0, -1, 8, s, d, spd, 50) == 0, "negative speed");
    ASSERT(frenet_plan(fh, 0, 0, 5, 8, nullptr, d, spd, 50) == 0, "NULL out_s");
    ASSERT(frenet_plan(fh, 0, 0, 5, 8, s, d, spd, 0) == 0, "max_pts 0");
    ASSERT(frenet_plan(nullptr, 0, 0, 5, 8, s, d, spd, 50) == 0, "NULL handle");
    ASSERT(frenet_plan(fh, 0, 0, 5, 8, s, d, spd, 50) >= 3,
           "valid plan still usable after rejections");
    frenet_destroy(fh);
    PASS();
}


static void test_overtake_target_from_low_speed(void) {
    TEST("overtake target 33 from ego 4 keeps slow candidates");
    /* r157_cut_out 几何：目标车道参考线 y=-5.25，ego 在源车道
     * (s=20,d=3.5,v=4)，静止障碍在源车道前方 25m、切出前车在
     * 50m。behavior 超车指令 33 时 FOT 候选终速全在 27..39，
     * 横移让开前先撞上 -> 整帧无候选；采样中心钳到 ego+6 后
     * 慢速横移候选存在，必须规划成功。 */
    FrenetHandle* fh = frenet_create(36.0, 4.0);
    ASSERT(fh != nullptr, "create");
    std::vector<double> wx, wy;
    for (int i = 0; i <= 40; i++) { wx.push_back(i * 5.0); wy.push_back(-5.25); }
    ASSERT(frenet_set_reference_path(fh, wx.data(), wy.data(),
                                     (int)wx.size()) == 0, "path");
    double ox[] = {45.0, 70.0}, oy[] = {-1.75, -1.75};
    double ow[] = {2.0, 2.0}, ol[] = {4.6, 4.6};
    double vx[] = {0.0, 11.0}, vy[] = {0.0, -3.2};
    ASSERT(frenet_set_obstacles_v(fh, ox, oy, ow, ol, vx, vy, 2) == 0,
           "obstacles");
    double s[50], d[50], spd[50];
    int n = frenet_plan(fh, 20.0, 3.5, 4.0, 33.0, s, d, spd, 50);
    ASSERT(n >= 3, "plan with overtake target from low speed, n=%d", n);
    frenet_destroy(fh);
    PASS();
}

static void test_standstill_follow_no_reverse_candidate(void) {
    TEST("standstill follow target 3.2 not hijacked by reverse candidate");
    /* bev_shadow 几何：参考线起点贴 ego（x=20 起、s0~0.007），
     * ego 静止，behavior FOLLOW 指令 3.2，同车道 32m 静止车 +
     * 相邻车道车 + 50m 行人。旧采样含 tv=-0.8 倒车候选：跑出
     * 样条域被截成 2 点、成本求和最低而胜出，bridge 因负速度
     * 整帧拒绝，planning 降级封顶锚在 v=0 永远起不了步
     * （间歇 DEAD SIGNAL，取决于起步竞态 ego 是否先蠕动）。
     * target=0/2.0 覆盖终速 0 候选末点 -1e-17 epsilon。 */
    for (double ego_v : {0.0, 0.05}) {
        for (double target : {3.2, 0.0, 2.0}) {
            FrenetHandle* fh = frenet_create(36.0, 4.0);
            ASSERT(fh != nullptr, "create");
            std::vector<double> wx, wy;
            for (int i = 0; i < 81; i++) {
                wx.push_back(20.0 + i * 2.5);
                wy.push_back(-1.75);
            }
            ASSERT(frenet_set_reference_path(fh, wx.data(), wy.data(),
                                             (int)wx.size()) == 0, "path");
            double ox[] = {52.0, 60.0, 70.0};
            double oy[] = {-1.75, -5.25, -1.75};
            double ow[] = {2.0, 2.0, 0.5};
            double ol[] = {4.6, 4.6, 0.5};
            double vx[] = {0.0, 0.0, 0.0};
            double vy[] = {0.0, 0.0, 0.0};
            ASSERT(frenet_set_obstacles_v(fh, ox, oy, ow, ol, vx, vy, 3) == 0,
                   "obstacles");
            double s[50], d[50], spd[50];
            int n = frenet_plan(fh, 0.00685, 0.0, ego_v, target,
                                s, d, spd, 50);
            ASSERT(n >= 3, "standstill plan ok ego_v=%.2f target=%.1f n=%d",
                   ego_v, target, n);
            for (int i = 0; i < n; i++) {
                ASSERT(spd[i] >= 0.0, "speed[%d]=%.3f negative", i, spd[i]);
                if (i > 0)
                    ASSERT(s[i] >= s[i - 1], "s decreasing at %d", i);
            }
            frenet_destroy(fh);
        }
    }
    PASS();
}

int main(void) {
    test_standstill_follow_no_reverse_candidate();
    test_overtake_target_from_low_speed();
    printf("=== frenet_bridge tests ===\n");
    test_create_validation();
    test_reference_path_validation();
    test_obstacle_validation();
    test_plan_input_validation();
    printf("\n%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
