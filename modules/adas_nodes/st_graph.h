/**
 * st_graph.h — ST 图 + DP 速度规划器（planning 重生 M1，纯 C，无第三方依赖）
 *
 * 设计文档：docs/PLANNING_SPEED_UPGRADE_DESIGN.md
 * Python 仿真：tools/speed_planner_sim.py（11/11 场景全 PASS 后移植）
 *
 * 职责：给定路径曲率剖面 + 障碍物 + 红绿灯硬停点 + 目标速度，
 * 输出沿 s 的速度剖面 spd_out[]。替换 planning_node 旧「线性斜坡 +
 * 红绿灯 override 堆」的机制（原 spd_out[i] = v0*(1-t)+command_speed*t
 * 只有 2s 固定斜坡，无曲率/制动/红灯距离自适应）。
 *
 * 算法（与 speed_planner_sim.py 的 dp_speed_profile 严格一致）：
 *   1. 静态约束 v_lim(s) = min(限速, 0.95·sqrt(a_lat_max/|κ(s)|), 制动自洽)
 *   2. ST 占据：静止/移动障碍物时空轨迹 + 红灯墙（t 全局时间，变绿消失）
 *   3. DP：沿 s 网格离散化，候选速度 v ∈ {0, 0.2, ..., v_lim}，
 *      cost = ω1·(v-v_target)² + ω2·a²，转移约束 |a| ≤ a_max
 *
 * 关键设计（仿真验证出的坑）：
 *   - 视界动态扩展：ST 图范围 = max(50m, 最近停点+5m) —— 红灯墙 60m 外
 *     也能从 42m 开始压速（等价 C 旧 brake_dist+20 提前触发）
 *   - 全局时间 t0：墙变绿才消失 —— 局部时间会在停稳后重规划时重置为 0，
 *     墙永远"没到变绿时刻" → v=0 闭锁死锁
 *   - 0.95 安全系数：DP 步长取整 + 闭环瞬时速度会略超曲率极限
 */

#ifndef FLOW_ST_GRAPH_H
#define FLOW_ST_GRAPH_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── 配置（与 Python 仿真常量一致）────────────────────────── */
#define STG_S_HORIZON      89.0   /* 轨迹最小长度 m（视界随停点扩展）。
                                   * 需 ≥ 发布轨迹覆盖长度：frenet_plan 最多 50 点
                                   * × ~2m ≈ 85m@13.8m/s。窗口短于轨迹时，窗口外
                                   * 轨迹点继承窗口末速度（全速），弯前 a_lat=v²κ
                                   * 超 5.0 → 可行性检查整帧 invalid（陆家嘴实测）。 */
#define STG_S_RES           1.0   /* s 分辨率 m */
#define STG_A_MAX           4.0   /* DP 转移最大加/减速度 m/s²（紧急上限） */
#define STG_A_BRAKE_COMFORT 2.6   /* 停点刹车剖面舒适减速度 m/s²：v_lim 制动自洽
                                   * 曲线用它而非 A_MAX。旧曲线按 4.0 画，14m/s
                                   * 时距停点 24.5m 才开始压速且要求立刻满
                                   * 4.0 减速才不越线，控制/消息滞后（慢
                                   * runner drops）一放大就全刹越线（cbd
                                   * nightly dip 定因）。2.6 在 14m/s 时
                                   * 37.7m 外平滑介入（control 近窗最小 v
                                   * 还会再提前约 1.5s 窗口）；试过 2.0：
                                   * 过早刹车打乱绿波相位，cbd 中位速
                                   * 13.5→10.3 两把复现。A_MAX 余量留给
                                   * 滞后纠偏，巡航不受影响。 */
#define STG_A_LAT_MAX       5.0   /* 横向加速度上限 m/s²（与 §8.5 一致） */
#define STG_V_MAX          36.0   /* 车辆物理顶 m/s；道路限速由 v_target 再收 */
#define STG_V_CAND_STEP     0.2   /* DP 候选速度离散步长 m/s */
#define STG_W1              1.0   /* cost: (v-v_target)² */
#define STG_W2              2.0   /* cost: a² */
#define STG_CURVE_SAFETY    0.85  /* 曲率约束安全系数：v_lim = 0.85·sqrt(a_lat_max/κ)。
                                   * 0.95 只剩 5% 余量，被速度剖面前视对齐（+0.3·v0
                                   * 米位移）+ 5m 采样 κ 噪声吃掉 → 发布轨迹在弯心
                                   * a_lat 恰超 5.0 → 可行性整帧 invalid（陆家嘴实测
                                   * κ=0.101/v=7.2/a_lat=5.2）。0.85 留 ~15% 余量。 */
#define STG_MAX_GRID        90    /* 视界扩展后的最大格数（50+40 停点） */
#define STG_MAX_OBS         16    /* 本车道 ST 占据障碍物上限 (M2: 扩至 16 容纳多目标与切入) */

/* ST 占据体：s0=起始弧长(ego 系), v=沿向速度, 占据半宽, t_enter=预计切入时刻(s) */
typedef struct {
    double s0;
    double v;
    double half_len;
    double t_enter;  /* 预计切入本车道时刻 s，<=0 表示已在本车道内 */
} StgObstacle;

/* 红灯墙：停止线前 wall_margin 处静止占据；t_red<0 表示一直红（无变绿） */
typedef struct {
    double stopline_s;   /* 停止线位置（ego 系，绝对坐标投影后） */
    double t_red;        /* 变绿时刻（全局时间）；<0 = 一直红 */
    double wall_margin;  /* 墙在停止线前距离（默认 1.0） */
} StgRedWall;

/* 规划输入 */
typedef struct {
    double v0;            /* 当前车速 m/s */
    double v_target;      /* 目标速度（behavior 指令；红灯时也允许 >0，
                             墙/制动约束强制刹停，绿灯后自然恢复 —— 非硬约束） */
    double t0;            /* 当前全局时间 s（墙变绿判定） */
    double stop_s;        /* 最近的硬停点（红灯墙位置，ego 系）；<0=无 */
    /* 曲率剖面：kappa_fn 逐 s 查询，返回 κ(s)；NULL=直道 */
    double (*kappa_fn)(double s, void* user);
    void*  kappa_user;
    int    n_obstacles;   /* 本车道 ST 占据障碍物数量 */
    StgObstacle obstacles[STG_MAX_OBS];
    int    n_walls;
    StgRedWall walls[4];
} StgInput;

/* 规划输出 */
typedef struct {
    double v_out[STG_MAX_GRID];  /* 每 s 格的速度 */
    double t_out[STG_MAX_GRID];  /* 每 s 格的累计时间 */
    int    n;                    /* 格数（视界/S_RES+1） */
    double horizon;              /* 实际视界 m */
} StgResult;

/**
 * 执行 ST 图 + DP 速度规划。
 * 返回 0 成功；v_out[i] 对应 s=i*S_RES 的速度剖面。
 * 调用方取 v_out[min(n-1, int(lookahead_s/S_RES))] 作为目标速度，
 * 其中 lookahead_s = 0.3·v0 + 前视（与 control 0.5s 前视点语义一致）。
 */
int st_graph_plan(const StgInput* in, StgResult* out);

/* 工具：曲率约束速度上限（与 Python curve_v_limit 一致） */
double stg_curve_v_limit(double kappa);

#ifdef __cplusplus
}
#endif

#endif /* FLOW_ST_GRAPH_H */
