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
 */
void router_graph_init(RouterGraph* g);

/**
 * 释放路由图内部堆内存。graph 本体（栈上/struct 内）由调用方负责。
 */
void router_graph_free(RouterGraph* g);

/**
 * 添加车道段。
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
 * cost 自动按 length + lane_change_penalty 计算。
 */
int router_add_edge(RouterGraph* g, int from_id, int to_id, int type);

/**
 * 自动构建车道拓扑：为同一lane_idx的相邻车道段加后继边，
 * 为同一road_id的相邻lane_idx加左右邻边。
 * lane_change_penalty: 变道惩罚代价（米等效）。
 */
void router_build_topology(RouterGraph* g, double lane_change_penalty);

/**
 * A* 路径搜索。
 *
 * @param g         路由图
 * @param from_id   起点车道段 ID
 * @param to_id     终点车道段 ID
 * @param path      输出路径
 * @return          0=成功, -1=无路可达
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
 * @param out_lane_count      输出 lane 数（可 NULL）
 * @return 0=建图完整（可能 0 lane）；-1=JSON 解析失败/无 edges；
 *         -2=建图不完整（无 id lane、重复 lane id、lane/edge 超上限、
 *         加边失败、合成 lane 超上限），图可部分使用但调用方必须显式
 *         处理，不得当完整图。successors 指向图外 road（route 过滤段）
 *         属合法，只计数日志，不判不完整。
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
