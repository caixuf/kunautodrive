#ifndef SCENARIO_ROUTER_H
#define SCENARIO_ROUTER_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ROUTER_MAX_LANES   8192    /* 完整 city_grid：5200 lane */
#define ROUTER_MAX_EDGES   32768   /* 完整 city_grid：~2 万有向边 */
#define ROUTER_MAX_PATH    256
#define ROUTER_MAX_LANE_IDX 10000  /* lane_idx 域上界（含对向 +100 偏移）；域外拒绝防 abs 差溢出 UB */

/* lane id 域契约（2026-12-18 ⑮第二块收口）：id 必须是
 * [0, ROUTER_MAX_LANES) 内唯一整数。A* 的 g_score/parent/closed
 * 均按 id 直接索引定长数组，域外 id（负数/>=8192）此前可达
 * 堆越界读写——add_lane/add_edge/astar 入口一律显式拒绝，
 * 不再有「超上限回退线性扫」的兼容面（仓内调用方 id 均为
 * 小整数顺序分配，JSON 建图 id 即 lanes[] 下标）。 */

/* 车道段 */
typedef struct {
    int     id;             /* 车道段唯一 ID */
    double  start_x;        /* 起点 x (m) */
    double  end_x;          /* 终点 x (m) */
    double  start_y;        /* 起点 y (m)，二维网格启发式用（默认 0） */
    double  end_y;          /* 终点 y (m) */
    int     lane_idx;       /* 车道索引 (0=最左) */
    int     road_id;        /* 所在道路段 ID */
    double  speed_limit;    /* 限速 (m/s) */
    double  length;         /* 车道段长度 (m) */
} RouterLane;

/* 拓扑边 */
typedef struct {
    int from_id;            /* 源车道段 ID */
    int to_id;              /* 目标车道段 ID */
    int type;               /* 0=后继, 1=左邻, 2=右邻 */
    double cost;            /* 通行代价 */
} RouterEdge;

/* 路由图。
 * 内部 lanes/edges/lane_index 均为堆分配（router_graph_init 分配、
 * router_graph_free 释放）：完整 city_grid 5200 lane 时结构体定长数组
 * 会达 ~1.3MB，放栈上（flowsim 协程/导航线程）有爆栈风险。 */
typedef struct {
    RouterLane* lanes;      /* [ROUTER_MAX_LANES] */
    int         lane_count;
    RouterEdge* edges;      /* [ROUTER_MAX_EDGES] */
    int         edge_count;
    int*        lane_index; /* lane_id → lanes[] 下标（-1=无），heuristic O(1) 查 */
} RouterGraph;

/* 路由结果 */
typedef struct {
    int lane_ids[ROUTER_MAX_PATH];   /* 车道段 ID 序列 */
    int count;
    double total_cost;
} RouterPath;

/**
 * 初始化路由图（堆分配 lanes/edges/lane_index，清空计数）。
 * 用完后必须调用 router_graph_free() 释放。
 * 分配失败时内部指针为 NULL，后续 add/astar 一律返回 -1
 * 显式失败，不解引用空指针冒充空图成功。
 */
void router_graph_init(RouterGraph* g);

/**
 * 释放路由图内部堆内存。graph 本体（栈上/struct 内）由调用方负责。
 */
void router_graph_free(RouterGraph* g);

/**
 * 添加车道段。id 须在 [0, ROUTER_MAX_LANES) 且未被占用，
 * 坐标/speed_limit 须有限、speed_limit >= 0、
 * lane_idx 须在 [0, ROUTER_MAX_LANE_IDX]。
 * @return 0=成功，-1=参数非法/重复 id/图满/未初始化（不写入）
 */
int router_add_lane(RouterGraph* g, int id, double start_x, double end_x,
                    int lane_idx, int road_id, double speed_limit);

/**
 * 添加车道段（二维坐标版本）。start_y/end_y 用于二维网格启发式，
 * 提高大地图（网格/环线）下 A* 的搜索质量。
 */
int router_add_lane_xy(RouterGraph* g, int id, double start_x, double end_x,
                       double start_y, double end_y,
                       int lane_idx, int road_id, double speed_limit);

/**
 * 添加拓扑边。type=0(后继), 1(左邻), 2(右邻)。
 * from_id/to_id 须为已添加的 lane（先加 lane 再加边），
 * 指向不存在 lane 的边显式拒绝，不留给 A* 扩张时越界/幻影节点。
 * cost 初始 0，由 router_build_topology 按 length/penalty 赋值；
 * 不调 build_topology 直接 astar 时全部边代价为 0（合法，见 astar）。
 * @return 0=成功，-1=参数非法/端点不存在/边表满（不写入）
 */
int router_add_edge(RouterGraph* g, int from_id, int to_id, int type);

/**
 * 自动构建车道拓扑：为同一lane_idx的相邻车道段加后继边，
 * 为同一road_id的相邻lane_idx加左右邻边，并给全部边赋代价
 * （后继=源 lane 长度，邻边=lane_change_penalty）。
 * lane_change_penalty 须有限且 >= 0（负代价破坏 A* 最优性）。
 * @return 0=成功；-1=penalty 非法（不改图）或边表满导致拓扑
 *         只建了一部分（已加边保留，调用方不得当完整拓扑用）
 */
int router_build_topology(RouterGraph* g, double lane_change_penalty);

/**
 * A* 路径搜索（decrease-key 用 lazy deletion + 陈旧条目跳过，
 * 启发式按全图最小「代价/中心距」比缩放保证 admissible，
 * 返回路径为真最优；边代价须有限且 >= 0，0 代价合法）。
 *
 * @param g         路由图
 * @param from_id   起点车道段 ID（须存在于图中）
 * @param to_id     终点车道段 ID（须存在于图中）
 * @param path      输出路径
 * @return          0=成功（path 为完整最优路径）；
 *                  -1=无路可达/起终点不存在或域外/边代价非法/参数非法；
 *                  -2=最优路径超过 ROUTER_MAX_PATH 段，无法完整
 *                     交付（path->count=0，不返回截断的半截路径
 *                     冒充成功——旧实现静默截断且起点段丢失）
 */
int router_astar(const RouterGraph* g, int from_id, int to_id, RouterPath* path);

/**
 * 获取指定位置所在的车道段 ID。
 * 遍历所有车道段，找到包含 x 坐标的车道段。
 * @return 车道段 ID, -1=未找到
 */
int router_lane_at(const RouterGraph* g, int road_id, int lane_idx, double x);

/**
 * 从 road_network JSON（map.json 经 resolve_map_reference 注入的
 * `road_network.edges[]`，每个 edge 的 `lanes[]` 含 id/direction/successors）
 * 构建车道级路由图。用于主循环初始化阶段把 lane 拓扑带进运行时（A* 接入）。
 *
 * - 每个 lane 分配递增整数图 id（router_add_lane_xy，几何取 lane centerline
 *   首末点，回退 edge centerline）；
 * - road_id = edge 的数字 id（legacy_id 或索引，与 json_to_xodr 生成的 xodr
 *   编号一致，保证 A* 输出能直接映射回 esmini road id）；
 * - 后继边（type=0，来自 lane.successors 字符串 id，代价 = 源 lane 长度）；
 * - 同 road 内同方向相邻 lane 的左右邻边（代价 = lane_change_penalty）。
 *
 * @param g                   目标图（调用前先 router_graph_init）
 * @param road_net_json       road_network 对象 JSON 字符串（含 edges[]）
 * @param lane_change_penalty 变道惩罚（米等效）
 * @param out_lane_count      输出已注册 lane 数（可 NULL；非 0 返回
 *                            时为失败/不完整前已注册数）
 * @return 波4统一口径（⑨ -2 不完整 + ⑮ -1 硬失败，硬失败优先）：
 *         0=建图完整（可能 0 lane；successors 指向图外 road 属
 *         route 过滤合法形态，只计数日志，不判不完整）；
 *         -2=建图不完整但有效子集已建成（无 id/坏 id lane、非
 *         object edge/lane、数值字段非法走回退、length_m 与几何
 *         不一致未采纳、自环 successor 等被跳过/未采纳项），图可
 *         部分使用但调用方必须显式处理，不得当完整图；
 *         -1=硬失败，图为部分构建状态应 free 后弃用（JSON 解析
 *         失败/无 edges/penalty 非法/lane id 重复含别名/lane 或
 *         edge 图满/合成 lane 超上限/OOM）。
 */
int router_build_from_map_json(RouterGraph* g, const char* road_net_json,
                               double lane_change_penalty, int* out_lane_count);

/**
 * 在 RouterGraph 中按 road_id + 方向查 forward 车道的图 id。
 * @param g         路由图
 * @param road_id   road 数字 id
 * @param direction 1=正向（lane.direction>0），-1=反向
 * @param lane_idx  车道索引（1=最内侧第一车道），<=0 时取该方向第一条
 * @return 图 lane id，找不到返回 -1
 */
int router_lane_id_in_road(const RouterGraph* g, int road_id, int direction,
                           int lane_idx);

#ifdef __cplusplus
}
#endif

#endif /* SCENARIO_ROUTER_H */
