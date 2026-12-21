/**
 * monitor_node.c — 系统监控节点插件
 *
 * 订阅感知、车辆状态、融合延迟等 topic，
 * 收集系统资源指标，导出 JSON 供 FlowBoard 仪表盘展示。
 *
 * NodePlugin 接口，编译为 libmonitor_node.so。
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "node_plugin.h"
#include "fp_env.h"          /* FTZ/DAZ 防 denormal → strtod 断言崩溃 */
#include "scheduler.h"       /* scheduler_task_count() — clang 视隐式声明为错误 */
#include "sysmonitor.h"
#include "flow_registry.h"
#include "topic_registry.h"
#include "scheduler.h"   /* scheduler_task_count 原型（否则隐式声明） */
#include "logger.h"
#include "stats_bridge.h"
#include "monitor_freshness.h"  /* remote 过期/偏斜阈值单源表 */
#include "dashboard_bridge.h"
#include "adas_msgs_gen.h"
#include "json_extract.h"
#include "clock_service.h"
#include "degrade_ladder.h"
#include "fault_inject.h"   /* L3-P2: 把注入状态导出到拓扑，供门禁确认注入已生效 */
#include "l3_edr.h"         /* L3-P2: EDR — L3 法规事件记录（激活/TOR/MRM/ODD/碰撞）*/
#include "health.h"
#include <pem_log.h>
#include <pem_runtime.h>
#include "platform_paths.h"
#include <cjson/cJSON.h>

#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#if defined(_WIN32)
#include <windows.h>
#endif

/* ── subnormal(denormal) 字面量兜底 ─────────────────────────
 * glibc strtod 对 subnormal（<~2.2e-308）科学计数数字存在已知断言 bug
 * （strtod_l.c:1496 `numsize==1 && n<d`，整进程 SIGABRT）。fp_env_init
 * (FTZ/DAZ) 从生成侧刷掉绝大多数，但仍有发布线程可能漏配（长跑随机触发）。
 * 这里在 cJSON_Parse 前把指数 <= -308 的科学计数数字原地重写为 0，
 * 作为宿 main 解析侧最后一层防线 —— 彻底杜绝 subnormal 字面量进 strtod。
 * 自动驾驶场景 <1e-308 的量无物理意义，钳零无副作用。 */
static void sanitize_subnormal_literals(char* s) {
    if (!s) return;
    char* p = s;
    while (*p) {
        if (*p == '"') {
            p++;
            while (*p) {
                if (*p == '\\' && p[1]) { p += 2; continue; }
                if (*p == '"') { p++; break; }
                p++;
            }
            continue;
        }
        char* num = p;
        if (*p == '-' || *p == '+') p++;
        int has_digit = 0;
        while ((*p >= '0' && *p <= '9') || *p == '.') {
            if (*p >= '0' && *p <= '9') has_digit = 1;
            p++;
        }
        if (!has_digit) { p = num + 1; continue; }
        if (*p != 'e' && *p != 'E') continue;   /* 普通数字，外层 while 靠 has_digit==0 推进 */
        char* epos = p;
        p++;
        int neg = 0;
        if (*p == '-') { neg = 1; p++; }
        else if (*p == '+') p++;
        if (!(*p >= '0' && *p <= '9')) { p = epos + 1; continue; }
        long ev = 0;
        while (*p >= '0' && *p <= '9') {
            if (ev < 100000) ev = ev * 10 + (*p - '0');
            p++;
        }
        if (neg && ev >= 300) {
            /* 数 < 1e-300（含 subnormal <~2.2e-308）→ 改写为 "0"。自动驾驶
             * 量没有 <1e-300 的物理意义；放宽到 300 是为防不同 libc/格式化
             * 路径把 subnormal 写成 1e-30x 边界值。 */
            size_t tail = strlen(p) + 1;
            *num = '0';
            memmove(num + 1, p, tail);
            p = num + 1;
        }
    }
}

/* cJSON_Parse 包装：解析前先钳掉 subnormal 字面量，防 strtod 断言崩溃。
 * Topic payload is a counted binary buffer, so callers handling a Message must
 * use the length-aware variant instead of assuming a trailing NUL. */
static cJSON* monitor_cJSON_ParseLength(const char* json, size_t len) {
    if (!json || len == 0) return NULL;
    char* buf = (char*)malloc(len + 1);
    if (!buf) return NULL;
    memcpy(buf, json, len);
    buf[len] = '\0';
    sanitize_subnormal_literals(buf);
    cJSON* r = cJSON_Parse(buf);
    free(buf);
    return r;
}

static cJSON* monitor_cJSON_Parse(const char* json) {
    return json ? monitor_cJSON_ParseLength(json, strlen(json)) : NULL;
}

static char* find_last_substring(char* haystack, const char* needle) {
    char* last = NULL;
    char* p = haystack;
    while ((p = strstr(p, needle)) != NULL) {
        last = p++;
    }
    return last;
}

static int find_or_add_name_slot(char* names, size_t stride, int count,
                                 const char* name) {
    for (int i = 0; i < count; i++) {
        char* slot = names + (size_t)i * stride;
        if (slot[0] == '\0' || strcmp(slot, name) == 0) {
            if (slot[0] == '\0') {
                size_t len = strnlen(name, stride - 1);
                memcpy(slot, name, len);
                slot[len] = '\0';
            }
            return i;
        }
    }
    return -1;
}

/* ── 节点本地状态 ───────────────────────────────────────────── */

/* ── ego 位姿历史 ────────────────────────────────────────────────
 * perception/obstacles 的 Obstacle 是**车体系**坐标并带 timestamp_us。把它映射回
 * 世界系（scene.perceived）必须配"同一时刻"的 ego 位姿：用最新位姿会引入一个感知
 * 周期的滞后（10Hz/20m/s → 米级偏移），让 evaluator 的识别率被系统性压低
 * （实测 ground_truth 直通也只得 0.85）。这里滚动保留最近若干帧位姿，按时间戳就近取。
 */
#define EGO_POSE_HIST 64
typedef struct {
    uint64_t ts_us;
    double   x, y, z, hdg;
} EgoPoseSample;

static struct {
    MessageBus*       bus;
    Transport*        transport;
    DiscoveryManager* discovery;
    Scheduler*        scheduler;

    /* 托管模式：嵌入 TaskBase，由 node_start_managed 派生线程跑 monitor_execute。
     * 取代原先自管的 pthread thread / running / should_stop 三件套。 */
    TaskBase   taskbase;

    SysMonitor* sysmon;
    SysMonitorSnapshot sysmon_cache;
    uint64_t slow_metrics_last_wall_us;
    char* registry_json_cache;
    bool embedded_mode;
    bool frequency_configured;
    PemLog pem_log;
    PemRuntime pem_runtime;
    bool pem_runtime_open;
    char pem_log_path[512];
    uint64_t pem_rotate_sec;
    uint64_t pem_rotate_bytes;
    uint64_t pem_max_total_bytes;
    uint32_t pem_max_segments;
    double pem_cpu_critical_pct;
    double pem_mem_critical_pct;
    uint64_t pem_last_error_log_us;
    struct {
        char topic[MSG_BUS_MAX_TOPIC_LEN];
        uint64_t drop_count;
        uint64_t deadline_count;
    } pem_topic_state[64];
    int pem_last_degrade_level;
    int pem_last_degrade_reason;

    /* ── L3-P2 EDR 边沿检测快照 ──
     * tor/state 与 odd/state 是 10~20Hz **持续**发布的，只有在跃迁时才写 PEM
     * 记录，否则稳态重复事件会把真正的取证信息淹掉。用上一次的码值做边沿检测。 */
    int pem_last_tor_code;       /* L3_EDR_TOR_*，-1 = 尚未收到 */
    int pem_last_odd_in;         /* 0/1，-1 = 尚未收到 */
    int pem_last_mrm_active;     /* 0/1，-1 = 尚未收到 */
    struct {
        char name[32];
        HealthStatus status;
    } pem_health_state[HEALTH_MAX_NODES];

    /* 订阅数据缓存 */
    /* 感知障碍缓存（perception/obstacles = ObstacleList 二进制，车体系）。
     * 旧实现把它 memcpy 进 latest_obstacles_json 后**从未读取**（死缓存），
     * 结果 CI evaluator 的"识别率"只能拿 vehicle/state 真值当感知——真值自比，
     * 感知坏了也测不出来。现在解析成结构化数据并输出 scene.perceived。 */
    ObstacleList    latest_perceived;
    pthread_mutex_t perceived_mutex;
    volatile int    has_perceived;
    /* 方向一：BEV 影子输出（bev/obstacles）观测。此前零订阅者、零精度门禁，
     * 只能靠 topic 频率判断"在跑"，无法判断"跑出来的东西对不对"。 */
    pthread_mutex_t bev_mutex;
    int             bev_count;
    uint64_t        bev_last_us;
    /* ego 位姿历史（scene.perceived 车体系→世界系的时刻对齐，见 ego_pose_at()） */
    EgoPoseSample   ego_pose_hist[EGO_POSE_HIST];
    int             ego_pose_hist_n;
    int             ego_pose_hist_head;
    pthread_mutex_t ego_pose_mutex;
    uint32_t        perceived_pose_fallback;  /* 位姿历史未命中次数（诊断用） */
    char latest_vehicle_state[8192];
    pthread_mutex_t vehicle_state_mutex; /* protects latest_vehicle_state + ego_road_id */
    double fusion_lat_avg_us;
    double fusion_lat_p50_us;
    double fusion_lat_p99_us;
    volatile int has_vehicle_state;

    /* 感知实体缓存（perception/tracked_objects，JSON，车体坐标系）。
     * 可视化与仿真解耦：前端实体渲染数据源可在「仿真真值 entities」与
     * 「感知输出 perception_entities」间切换（scene_source 参数）。
     * tracked_objects 的 KF 状态本质是世界系，仅输出时转为车体系；monitor
     * 用同一份 vehicle/state ego pose 逆变换回世界系（恰好抵消 tracker 的变换）。 */
    char latest_tracked_objects[65536];
    pthread_mutex_t tracked_mutex;
    volatile int has_tracked_objects;
    /* 实体渲染数据源：pick(pipeline) 读 "scene_source"
     *   = "perception" → 前端实体渲染用 perception_entities（感知输出）
     *   = 其它/默认     → 用 entities（仿真真值）。 */
    char scene_source[16];

    /* §11.1 测量回路：CTE 监控 */
    volatile double latest_cte;       /* 最新横向跟踪误差 (m) */
    double cte_fail_timer;            /* CTE 超阈值持续计时 (s) */
    double cte_fail_threshold;        /* CTE 触发 FAIL 的阈值 (m) */
    double cte_fail_timeout;          /* CTE 持续超阈值超过此时间触发 FAIL (s) */

    /* NOA 驾驶模式 (来自 planning/trajectory 的 "mode=" / "route_lane="
     * 追加字段，见 planning_node.c / control_node.c)。用于仪表盘展示当前
     * 模式层级 (NA/ACC/CP/NP/NOA) 及 NOA 导航驱动的目标车道。
     *
     * NOA Phase 6: 同时缓存 trajectory 的 path 数组（Frenet [s,d,spd]），
     * 透传给 3D 前端画规划轨迹线。planning 消息是 JSON + 尾部文本混合，
     * path 在 JSON 部分内，cJSON 解析时忽略尾部文本。 */
    char driver_mode[32];
    int  route_lane;
    char trajectory_path_json[4096];  /* 世界 ENU path，如 [[x,y,spd],...] */
    int  ego_road_id;                 /* ego 所在道路段 id（flowsim_node 发布） */

    /* 行为规划状态（来自 behavior/state JSON topic）*/
    char behavior_state_json[2048];
    /* L3-P1：ODD/TOR 状态（来自 odd/state、tor/state JSON topic） */
    char odd_state_json[2048];
    char tor_state_json[2048];
    /* 控制层 debug（来自 control/debug JSON topic，全链路横向调试） */
    char control_debug_json[2048];
    /* 规划层 debug（来自 planning/debug JSON topic，全链路横向调试） */
    char planning_debug_json[2048];
    /* protects behavior_state_json/control_debug_json/planning_debug_json:
     * transport 回调写、monitor 主循环读；无锁时半写 JSON 进入 strtod 可触发
     * glibc strtod_l 断言 abort（full17 长跑实测 SIGABRT）。 */
    pthread_mutex_t debug_cache_mutex;
    /* 车道级定位（来自 localization/lane_match，诊断透传：权威 Frenet 解算
     * 与 vehicle/state 快照的漂移） */
    char lane_match_json[1024];

    /* L3-P2 定位完整性（来自 fusion/localization 的 loc_* 字段）。
     * 单独缓存：fusion/localization 是 20Hz 全量状态 JSON，只取完整性相关
     * 字段，避免把整个定位状态塞进拓扑。 */
    char localization_json[768];
    /* 感知车道线（来自 perception/lanes，诊断透传：沙箱合成边界 + 世界坐标
     * 折线 pts）。boundaries ≤ 8 条 × 17 点 × 2 坐标，故留 8KB。 */
    char perceived_lanes_json[8192];
    /* 占用栅格（来自 perception/traversability 的 text JSON，含 cells_b64：
     * 4096 cell 的 uint8 base64 ≈5.5KB + 摘要字段，留 8KB）。诊断透传，
     * 前端画 mini BEV；无消费者时也不逃税于 lock。 */
    char traversability_json[8192];
    /* M2: 运动预测 (来自 prediction/tracks，透传至 metrics.scene.predictions) */
    char prediction_tracks_json[65536];
    volatile int has_prediction_tracks;
    pthread_mutex_t prediction_mutex;
    /* 安全故障注入/超时证据：保留最近一条完整 JSON，供 dashboard 与 CI evaluator
     * 消费。锁避免 topic 回调写入与 dashboard 序列化并发。 */
    char safety_evidence_json[2048];
    pthread_mutex_t safety_evidence_mutex;
    volatile int has_safety_evidence;
    volatile int has_planning;

    /* Phase 2: 道路几何缓存（从 road/geometry topic 获取，flowsim_node 发布） */
    double road_curve_start_x;
    double road_curve_length_m;
    double road_curve_offset_m;
    volatile int has_road_geometry;

    /* Phase 3: scene/frame 缓存（从 flowsim_node 发布）。
     * 只缓存 road_network 部分（entities 由 vehicle/state 覆盖，无需重复）。
     * road_network 含 edges[]，每条 edge 有 nodes[[x,y],...]，供 3D 前端
     * 用 CatmullRomCurve3 + TubeGeometry 构建多段道路网络。
     *
     * NOA Phase 2.2: 透传 scene/frame 的完整 entities 数组（不再过滤
     * etc_gate / stop_line）。vehicle/state 的 obstacles 仅承载前 16 个 NPC
     * 车辆/行人（MAX_OBS_SCENE=16），而 NOA 24-NPC 场景需要前端能渲染全部 24
     * 个 NPC + ego + 红绿灯 + ETC 门架 + 停止线。完整 entities 透传后，前端
     * (vis/main.js) 优先消费 scn.entities，scn.obstacles 作为旧场景 fallback。 */
    char   scene_road_network_json[262144]; /* road_network（edges 数组，每段含 nodes[[x,y,z],...]）
                                          * 原 8192 在 5x5km 网格地图（~12KB）就会被截断 → cJSON_Parse 失败
                                          * → 前端 3D 路网消失。扩到 256KB 容纳 OSM 真实城市地图。 */
    char   scene_entities_json[262144];  /* 完整 entities（NOA 24 NPC + ego + TL/ETC/StopLine）
                                          * 原 16384 在 24-NPC 场景下会被截断 → cJSON_Parse 返回 NULL
                                          * → export_dashboard_json 静默丢弃 scene.entities，
                                          *   前端 3D 场景只剩 ego。扩到 256KB 足够 100+ 实体。 */
    char   scene_ego_json[4096];        /* ego 实体 JSON（含 lights/brake/vx/vy，~1.5KB 实测） */
    char   scene_construction_json[1024]; /* construction_zones（施工区几何，后端单一事实源，透传给前端） */
    char   scene_friction_json[2048];     /* friction_zones（局部湿滑摩擦区，透传给前端贴花） */
    char   scene_parking_goal_json[512];  /* parking_goal（开放空间泊车目标车位，透传给前端框线渲染） */
    char   scene_park_out_json[512];      /* park_out（B1/起步泊出目标） */
    char   scene_parking_slots_json[2048];/* parking_slots（地面停车场多候选车位数组） */
    char   scene_facilities_json[16384];  /* 附近设施真值 OBB 数组（充电桩/防撞柱/轮挡/花坛等） */
    char   scene_scenario_name[64]; /* 场景语义名，供前端选择专属设施 */
    char   scene_lighting[16];
    char   scene_weather[16];
    double scene_visibility_m;
    /* D3-2 traffic_density 自动补给结果（flowsim 启动期既成事实，每帧随静态段重发）。
     * 定长 5 标量，故直接缓存字段而非缓存 JSON 字符串再 reparse（construction_zones
     * 那种做法是为变长数组）。enabled=0 → 本帧没有 traffic_density 块 → 不 emit，
     * 评估器据此区分"场景没声明"与"声明了但 spawn 0 辆"。 */
    int    scene_td_enabled;
    int    scene_td_cars_per_km;
    int    scene_td_route_segs;
    int    scene_td_spawned;
    int    scene_td_npc_route;
    int    scene_td_pool_full;
    /* 方向三：NPC MOBIL/加塞完成次数（flowsim 每帧发，0 也要可读）。 */
    int    scene_npc_lc_completed;
    char   scene_init_fingerprint[32];  /* 方向五：启动期初始化指纹（hex） */
    char   scene_world_layout_hash[32]; /* WorldEngine 权威世界编译清单哈希 */

#define MAX_SAMPLES 200  /* samples 环形缓冲长度：50ms 采样 × 200 = 10s 窗口 */
    /* ── samples 环形缓冲：最近 ~10s 的 ego 快照 ── */
    struct {
        double t;       /* UNIX 时间戳 (秒) */
        double x, y;    /* ego 位置 */
        double heading; /* ego 朝向 */
        double speed;   /* ego 速度 */
        double steer;   /* steer 指令 */
    } samples[MAX_SAMPLES];
    int samples_head;   /* 下一个写入位置 */
    int samples_count;  /* 已写入的有效帧数 */
    double last_sample_t; /* 上次采样时间（50ms 降采样节流） */

    /* ── 流水线延迟监控 ── */
    uint64_t last_perception_us;     /* 最新 perception/obstacles 到达时间 */
    uint64_t last_planning_us;       /* 最新 planning/trajectory 到达时间 */
    uint64_t last_fusion_us;         /* 最新 fusion/localization 到达时间 */
    uint64_t last_control_us;        /* 最新 control/raw_cmd 到达时间 */

    volatile int has_scene_frame;
    volatile double scene_t_us;         /* scene/frame 仿真时间戳（前端时间轴） */
    /* P3 修复：scene_frame 缓存 mutex。on_scene_frame 在消息总线线程 memcpy
     * scene_entities_json，export_dashboard_json 在主线程 cJSON_Parse 同一 buffer。
     * 无锁时 cJSON_Parse 可能读到半新半旧的 JSON（memcpy 写到一半），产生
     * "全 NPC 同时前移 200m" 的伪位移 → evaluator 误报 npc teleport FAIL。
     * 加锁保证读到的永远是完整的某一帧 JSON。 */
    pthread_mutex_t scene_frame_mutex;

    /* 节点拓扑: 从 flowengine/node_info topic 收集 (B 方案) */
    /* 容量必须 ≥ 单条 pipeline 编排的最大节点数，否则超出的广播被静默丢弃。
     * 2026-09-28 实测：config/pipeline.json 有 17 个节点（含 monitor 自身），
     * 上限 16 时 monitor 自己的自描述广播正好排在第 17 条被丢掉 ——
     * state_file 里就没有 monitor 节点，demo_evaluator 随即报 8 条
     * "missing topology edge ... --> monitor"，而 launcher 日志一片干净。
     * pipeline_car.json 更有 19 个节点，早已溢出。取 32 留出余量。 */
#define MAX_TOPO_NODES 32
    char node_info_json[MAX_TOPO_NODES][2048];  /* 每个节点的原始 JSON（需能容纳最长节点的 self-description JSON） */
    int  node_info_count;
    int  node_info_dropped;   /* 因容量满被丢弃的广播数（>0 说明 MAX_TOPO_NODES 又不够了） */

    /* 导出路径 */
    char state_file[512];

    /* 跨进程 stats bridge */
    IpcChannel* stats_ch;
    uint64_t stats_retry_after_us;
    /* stats bridge subscriber：聚合其它进程的 bus/topic 统计，
     * 供 export_dashboard_json 输出全局指标（而非仅本进程）。
     * 注意：本节点也会 publish stats，subscriber 回调里按 source_name
     * 过滤掉自己发的包，避免自收自发导致重复计数。 */
    IpcChannel* stats_sub;
    pthread_mutex_t remote_stats_mutex;
#define MONITOR_MAX_REMOTE_SRCS 16
    struct {
        char            source_name[64];
        StatsPacket     pkt;
        int             valid;
        uint64_t        anchor_us;   /* monotonic 有效锚点（接收-生产者年龄） */
        double          producer_ts; /* 有效生产者时刻（钳到接收时刻） */
    } remote_stats[MONITOR_MAX_REMOTE_SRCS];
    int remote_stats_count;
    uint64_t remote_stats_expired;   /* 死源过期计数（导出可见） */
    uint64_t remote_stats_rejected;  /* 畸形/旧包/槽满拒收计数 */

    /* 跨进程 dashboard JSON bridge */
    IpcChannel* dashboard_ch;
    uint64_t dashboard_retry_after_us;

    /* 配置 */
    double frequency_hz;
    double lane_width;
    int    lane_count;
} g;

/* lock-step 参与方槽位：monitor 注册后 flowsim 首 tick 必须等
 * monitor 就绪才推进，采样起点与墙钟启动抖动解耦。 */
static ClockLockstepSlot g_lockstep;

static int monitor_write_pem_runtime_record(const PemRuntimeRecord* record,
                                            void* user_data) {
    (void)user_data;
    int rc = pem_log_write(&g.pem_log, record->type, record->flags,
                           record->monotonic_us, record->realtime_us,
                           record->name, record->values, record->critical);
    if (rc != 0 &&
        record->monotonic_us - g.pem_last_error_log_us >= 1000000ULL) {
        LOG_ERROR("monitor", "PEM runtime write failed: %s", record->name);
        g.pem_last_error_log_us = record->monotonic_us;
    }
    return rc;
}

static void monitor_try_reopen_ipc_bridges(void) {
    uint64_t now_us = clock_now_us();

    if (!g.stats_ch && now_us >= g.stats_retry_after_us) {
        g.stats_ch = stats_bridge_publisher_open();
        if (g.stats_ch) {
            LOG_INFO("monitor", "stats bridge publisher reopened");
            g.stats_retry_after_us = 0;
        } else {
            g.stats_retry_after_us = now_us + 1000000ULL;
        }
    }

    if (!g.dashboard_ch && now_us >= g.dashboard_retry_after_us) {
        g.dashboard_ch = dashboard_bridge_publisher_open();
        if (g.dashboard_ch) {
            LOG_INFO("monitor", "dashboard bridge publisher reopened");
            g.dashboard_retry_after_us = 0;
        } else {
            g.dashboard_retry_after_us = now_us + 1000000ULL;
        }
    }
}

/* 取时间戳最接近 ts_us 的历史位姿。命中返回 1；无历史或偏差 > 500ms 返回 0。 */
static int ego_pose_at(uint64_t ts_us, double* x, double* y, double* z, double* hdg) {
    int best = -1;
    uint64_t best_dt = UINT64_MAX;
    pthread_mutex_lock(&g.ego_pose_mutex);
    for (int i = 0; i < g.ego_pose_hist_n; i++) {
        uint64_t t = g.ego_pose_hist[i].ts_us;
        uint64_t dt = (t > ts_us) ? (t - ts_us) : (ts_us - t);
        if (dt < best_dt) { best_dt = dt; best = i; }
    }
    if (best >= 0 && best_dt <= 500000ULL) {
        if (x) *x = g.ego_pose_hist[best].x;
        if (y) *y = g.ego_pose_hist[best].y;
        if (z) *z = g.ego_pose_hist[best].z;
        if (hdg) *hdg = g.ego_pose_hist[best].hdg;
    }
    pthread_mutex_unlock(&g.ego_pose_mutex);
    return best >= 0 && best_dt <= 500000ULL;
}

/* ── 订阅回调 ────────────────────────────────────────────────── */

/* perception/obstacles 订阅回调 — 解析 ObstacleList（二进制，车体系）。
 * 用生成的 deserialize（线格式）而不是 memcpy 结构体：ObstacleList 的
 * sizeof(5144) != 线格式(4496)，见 ci/gates/msg_layout_check.py。 */
static void on_obstacles(const Message* msg, void* user_data) {
    (void)user_data;
    g.last_perception_us = clock_now_us();
    if (!msg || msg->data_size == 0) return;
    const uint8_t* data = (const uint8_t*)message_bus_message_data(msg);
    if (!data) return;
    ObstacleList parsed;
    if (ObstacleList_deserialize(&parsed, data, msg->data_size) != 0) return;
    if (parsed.count > 128) parsed.count = 128;
    pthread_mutex_lock(&g.perceived_mutex);
    g.latest_perceived = parsed;
    g.has_perceived = 1;
    pthread_mutex_unlock(&g.perceived_mutex);
}

/* bev/obstacles 订阅回调（方向一）：BEV 影子输出也是 ObstacleList 二进制。
 * 只缓存 count/时间戳 —— 评估器用它和 scene 真值目标数做影子对比。 */
static void on_bev_obstacles(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;
    const uint8_t* data = (const uint8_t*)message_bus_message_data(msg);
    if (!data) return;
    ObstacleList parsed;
    if (ObstacleList_deserialize(&parsed, data, msg->data_size) != 0) return;
    pthread_mutex_lock(&g.bev_mutex);
    g.bev_count = (int)(parsed.count > 128 ? 128 : parsed.count);
    g.bev_last_us = clock_now_us();
    pthread_mutex_unlock(&g.bev_mutex);
}

/* perception/tracked_objects 订阅回调 — 缓存感知语义障碍物（JSON，车体系）。
 * 由 object_tracker_node 发布（KF 跟踪 + 静态/动态分类），供可视化与仿真解耦
 * 时作为「感知实体」数据源。锁内 memcpy 到共享缓存，锁外由 export 解析。 */
static void on_tracked_objects(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    size_t copy = msg->data_size < sizeof(g.latest_tracked_objects) - 1
                  ? msg->data_size : sizeof(g.latest_tracked_objects) - 1;
    char sanitized[sizeof(g.latest_tracked_objects)];
    memcpy(sanitized, ((const uint8_t*)message_bus_message_data(msg)), copy);
    sanitized[copy] = '\0';
    sanitize_subnormal_literals(sanitized);
    pthread_mutex_lock(&g.tracked_mutex);
    memcpy(g.latest_tracked_objects, sanitized, strlen(sanitized) + 1);
    g.has_tracked_objects = 1;
    pthread_mutex_unlock(&g.tracked_mutex);
}

static void on_vehicle_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    char sanitized[sizeof(g.latest_vehicle_state)];
    size_t copy = msg->data_size < sizeof(g.latest_vehicle_state) - 1
                  ? msg->data_size : sizeof(g.latest_vehicle_state) - 1;
    memcpy(sanitized, ((const uint8_t*)message_bus_message_data(msg)), copy);
    sanitized[copy] = '\0';
    sanitize_subnormal_literals(sanitized);
    /* 先在栈上清洗，再发布到共享缓存。旧实现先写 g.latest_vehicle_state 再原地
     * sanitize，monitor 主线程可能在窗口内 json_extract_double(atof→strtod)
     * 读到 subnormal，触发 glibc strtod_l 断言 abort。 */
    pthread_mutex_lock(&g.vehicle_state_mutex);
    memcpy(g.latest_vehicle_state, sanitized, strlen(sanitized) + 1);
    g.has_vehicle_state = 1;
    /* 提取 ego 所在 road_id，供 trajectory_edge_id 用 */
    g.ego_road_id = json_extract_int(g.latest_vehicle_state, "road_id");
    pthread_mutex_unlock(&g.vehicle_state_mutex);

    /* 记一笔带时间戳的 ego 位姿，供 scene.perceived 的时刻对齐 */
    {
        double px = json_extract_double(g.latest_vehicle_state, "x");
        double py = json_extract_double(g.latest_vehicle_state, "y");
        double pz = json_extract_double(g.latest_vehicle_state, "z");
        double ph = json_extract_double(g.latest_vehicle_state, "hdg");
        if (isnan(pz)) pz = 0.0;
        pthread_mutex_lock(&g.ego_pose_mutex);
        EgoPoseSample* slot = &g.ego_pose_hist[g.ego_pose_hist_head];
        slot->ts_us = clock_now_us();
        slot->x = px; slot->y = py; slot->z = pz; slot->hdg = ph;
        g.ego_pose_hist_head = (g.ego_pose_hist_head + 1) % EGO_POSE_HIST;
        if (g.ego_pose_hist_n < EGO_POSE_HIST) g.ego_pose_hist_n++;
        pthread_mutex_unlock(&g.ego_pose_mutex);
    }
}

/* 收集其他节点的自描述广播 */
static void on_node_info(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    if (g.node_info_count >= MAX_TOPO_NODES) {
        /* 容量溢出必须可见：静默丢弃会让拓扑缺节点，下游 evaluator 只能
         * 报 "missing topology edge"，指不到真正的根因。 */
        g.node_info_dropped++;
        if (g.node_info_dropped == 1 || g.node_info_dropped % 50 == 0) {
            LOG_WARN("monitor",
                     "node topology truncated: %d node_info broadcasts dropped "
                     "(MAX_TOPO_NODES=%d) — topology is incomplete, raise the cap "
                     "in monitor_node.c", g.node_info_dropped, MAX_TOPO_NODES);
        }
        return;
    }
    size_t copy = msg->data_size < sizeof(g.node_info_json[0]) - 3
                  ? msg->data_size : sizeof(g.node_info_json[0]) - 3;
    memcpy(g.node_info_json[g.node_info_count], ((const uint8_t*)message_bus_message_data(msg)), copy);
    /* 截断保护: 若原始 JSON 被截断（msg->data_size > 缓冲区容量）, 确保闭括号完整,
     * 避免生成非法 JSON 导致整个 state file 解析失败（scene 等数据丢失）。 */
    if (msg->data_size >= sizeof(g.node_info_json[0]) - 3) {
        size_t end = copy;
        while (end > 0 && g.node_info_json[g.node_info_count][end - 1] != '}') end--;
        if (end > 0) {
            /* 确保末尾有 ]} 或至少 } */
            if (end >= 2 && g.node_info_json[g.node_info_count][end - 2] == ']') {
                copy = end;
            } else if (end >= 1) {
                /* 在截断处补上 ]} */
                copy = end;
                g.node_info_json[g.node_info_count][copy++] = ']';
                g.node_info_json[g.node_info_count][copy++] = '}';
            }
        }
    }
    g.node_info_json[g.node_info_count][copy] = '\0';
    g.node_info_count++;
}

/* ── 跨进程 stats bridge 订阅回调 ──────────────────────────── */
/*
 * 收到其它进程的 StatsPacket 时，按 source_name 聚合到 remote_stats[]。
 * 过滤掉本节点自己发的包（source_name == "monitor_node"），避免自收自发
 * 导致重复计数。export_dashboard_json 读取这些聚合值输出全局指标。
 */
/* 过期扫描（持 remote_stats_mutex 调用）：死源计数不得永久
 * 聚合进 dashboard——dashboard 是前端主数据源，这里过期
 * 与 flowmond summary 同口径（monitor_remote_stats_stale_sec() 单源，R4）。
 * 返回仍活跃的源数。 */
static int remote_stats_prune_locked(uint64_t now_mono_us) {
    /* 阈值每轮扫描取一次快照，同 flowmond 侧口径（R5）。 */
    const double remote_stale_sec = monitor_remote_stats_stale_sec();
    int active = 0;
    for (int i = 0; i < g.remote_stats_count; i++) {
        if (!g.remote_stats[i].valid) continue;
        double age = now_mono_us > g.remote_stats[i].anchor_us
            ? (double)(now_mono_us - g.remote_stats[i].anchor_us) / 1000000.0
            : 0.0;
        if (age > remote_stale_sec) {
            g.remote_stats[i].valid = 0;
            g.remote_stats_expired++;
        } else {
            active++;
        }
    }
    return active;
}

static void on_remote_stats(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size < sizeof(StatsPacket)) return;
    /* IPC 对端不可信：先有界拷贝再验，source_name/topic 可能
     * 无 NUL，topic_count 可能越界，生产者时刻可能陈旧/伪造。
     * source_name 自报无认证，信任域见 monitor_freshness.h。 */
    StatsPacket clean = *(const StatsPacket*)message_bus_message_data(msg);
    clean.source_name[sizeof(clean.source_name) - 1] = '\0';
    if (!clean.source_name[0]) goto rejected;
    if (strcmp(clean.source_name, "monitor_node") == 0) return;  /* 跳过自己 */
    if (clean.topic_count > STATS_BRIDGE_MAX_TOPICS)
        clean.topic_count = STATS_BRIDGE_MAX_TOPICS;
    for (uint32_t i = 0; i < clean.topic_count; i++)
        clean.topics[i].topic[sizeof(clean.topics[i].topic) - 1] = '\0';

    double now_rt = (double)clock_now_realtime_us() / 1000000.0;
    double producer_ts = (double)clean.producer_timestamp_sec;
    double age = now_rt - producer_ts;
    if (clean.producer_timestamp_sec == 0 ||
        age > monitor_remote_stats_stale_sec() ||
        age < -(double)MONITOR_PRODUCER_FUTURE_SKEW_SEC) goto rejected;
    uint64_t now_mono_us = clock_now_monotonic_wall_us();
    uint64_t anchor_us = now_mono_us;
    if (age > 0) {
        uint64_t age_us = (uint64_t)(age * 1000000.0);
        anchor_us = now_mono_us > age_us ? now_mono_us - age_us : 0;
    }
    double effective_ts = producer_ts < now_rt ? producer_ts : now_rt;

    pthread_mutex_lock(&g.remote_stats_mutex);
    remote_stats_prune_locked(now_mono_us);
    int slot = -1;
    for (int i = 0; i < g.remote_stats_count; i++) {
        if (strcmp(g.remote_stats[i].source_name, clean.source_name) == 0) {
            slot = i;
            break;
        }
    }
    /* 同源旧包回放不盖新包（槽已过期时允许重锚） */
    if (slot >= 0 && g.remote_stats[slot].valid &&
        effective_ts < g.remote_stats[slot].producer_ts - 0.001) {
        g.remote_stats_rejected++;
        pthread_mutex_unlock(&g.remote_stats_mutex);
        return;
    }
    if (slot < 0) {
        for (int i = 0; i < g.remote_stats_count; i++) {
            if (!g.remote_stats[i].valid) { slot = i; break; }
        }
    }
    if (slot < 0 && g.remote_stats_count < MONITOR_MAX_REMOTE_SRCS) {
        slot = g.remote_stats_count++;
    }
    if (slot >= 0) {
        snprintf(g.remote_stats[slot].source_name,
                 sizeof(g.remote_stats[slot].source_name),
                 "%s", clean.source_name);
        g.remote_stats[slot].pkt         = clean;
        g.remote_stats[slot].valid       = 1;
        g.remote_stats[slot].anchor_us   = anchor_us;
        g.remote_stats[slot].producer_ts = effective_ts;
    } else {
        g.remote_stats_rejected++;  /* 槽满拒收计数，不静默丢 */
    }
    pthread_mutex_unlock(&g.remote_stats_mutex);
    return;
rejected:
    pthread_mutex_lock(&g.remote_stats_mutex);
    g.remote_stats_rejected++;
    pthread_mutex_unlock(&g.remote_stats_mutex);
}

/* planning/trajectory 订阅 — 提取规划轨迹路径点，供 3D 前端绘制轨迹线。
 *
 * planning 消息已从 JSON 迁移到二进制 Trajectory 结构体（2581B），
 * 包含 64 个世界坐标轨迹点。strstr+sscanf 在二进制数据上搜索 "mode="
 * 会匹配随机字节 -> sscanf(strtod_l) 触发 glibc 断言崩溃（详见 §7.2.4
 * bug 复盘）。现在优先用 Trajectory_deserialize 解析二进制数据，
 * 解析成功后将 points[] 构建为 [[x,y,v],...] 紧凑 JSON 缓存，
 * cJSON_Parse 仅作为旧版 JSON 回退路径保留。 */
static void on_planning_trajectory(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    g.last_planning_us = clock_now_us();

    /* route_lane 唯一属主 = planning/debug（on_planning_debug）。
     * 旧文本解析（trajectory 尾部 "route_lane="）删除时这里曾遗留
     * g.route_lane = 0 每帧清零，与 2Hz 的 debug 回填打拍 → 仪表盘
     * NOA 车道指示 0↔2 闪烁（2026-08-05 实测 100 采样 99 次翻转）。 */

    /* ── 二进制 Trajectory 反序列化（主路径） ── */
    Trajectory traj;
    if (Trajectory_deserialize(&traj, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) == 0) {
        if (traj.valid && traj.point_count > 0) {
            /* 构建 path JSON: [[x0,y0,v0], [x1,y1,v1], ...] */
            cJSON* path_arr = cJSON_CreateArray();
            uint16_t n = traj.point_count < 64 ? traj.point_count : 64;
            for (uint16_t i = 0; i < n; i++) {
                cJSON* pt = cJSON_CreateArray();
                cJSON_AddItemToArray(pt, cJSON_CreateNumber(traj.points[i].x));
                cJSON_AddItemToArray(pt, cJSON_CreateNumber(traj.points[i].y));
                cJSON_AddItemToArray(pt, cJSON_CreateNumber(traj.points[i].v));
                cJSON_AddItemToArray(path_arr, pt);
            }
            char* path_str = cJSON_PrintUnformatted(path_arr);
            cJSON_Delete(path_arr);
            if (path_str) {
                size_t len = strlen(path_str);
                if (len >= sizeof(g.trajectory_path_json))
                    len = sizeof(g.trajectory_path_json) - 1;
                memcpy(g.trajectory_path_json, path_str, len);
                g.trajectory_path_json[len] = '\0';
                free(path_str);
            }
        }
        g.has_planning = 1;
        return;
    }

    /* ── 回退：旧版 JSON 路径（trajectory 消息仍是 JSON 格式时） ── */
    cJSON* root = monitor_cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (root) {
        cJSON* path = cJSON_GetObjectItem(root, "path");
        if (path && cJSON_IsArray(path)) {
            char* path_str = cJSON_PrintUnformatted(path);
            if (path_str) {
                size_t len = strlen(path_str);
                if (len >= sizeof(g.trajectory_path_json))
                    len = sizeof(g.trajectory_path_json) - 1;
                memcpy(g.trajectory_path_json, path_str, len);
                g.trajectory_path_json[len] = '\0';
                free(path_str);
            }
        }
        cJSON_Delete(root);
    }

    g.has_planning = 1;
}

/* Phase 2: road/geometry 订阅 — 从 flowsim_node 获取弯道参数，
 * 替代此前从 vehicle/state 间接读取 road_curve_sx/len/off 的方式。 */
static void on_road_geometry(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    const char* d = (const char*)((const uint8_t*)message_bus_message_data(msg));
    cJSON* root = monitor_cJSON_Parse(d);
    if (root) {
        cJSON* item;
        if ((item = cJSON_GetObjectItem(root, "curve_start_x")))  g.road_curve_start_x = item->valuedouble;
        if ((item = cJSON_GetObjectItem(root, "curve_length_m"))) g.road_curve_length_m = item->valuedouble;
        if ((item = cJSON_GetObjectItem(root, "curve_offset_m"))) g.road_curve_offset_m = item->valuedouble;
        if ((item = cJSON_GetObjectItem(root, "lane_width")))     g.lane_width = item->valuedouble;
        if ((item = cJSON_GetObjectItem(root, "lane_count")))     g.lane_count = (int)item->valuedouble;
        cJSON_Delete(root);
    }
    g.has_road_geometry = 1;
}

/* M2: prediction/tracks 订阅 — 缓存最新预测 JSON 供 export_dashboard_json 透传至 metrics.scene.predictions */
static void on_prediction_tracks(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;
    size_t len = strlen((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (len >= sizeof(g.prediction_tracks_json)) len = sizeof(g.prediction_tracks_json) - 1;
    pthread_mutex_lock(&g.prediction_mutex);
    memcpy(g.prediction_tracks_json, ((const uint8_t*)message_bus_message_data(msg)), len);
    g.prediction_tracks_json[len] = '\0';
    g.has_prediction_tracks = 1;
    pthread_mutex_unlock(&g.prediction_mutex);
}

/* Phase 3: scene/frame 订阅 — 从 flowsim_node 获取完整场景帧。
 * 提取 road_network（多段道路）+ 完整 entities 数组（NOA Phase 2.2 改为
 * 透传全部实体，不再过滤 etc_gate/stop_line）。
 * road_network 透传给 3D 前端用于 CatmullRomCurve3 + TubeGeometry
 * 多段道路渲染；entities 透传给前端用于渲染全部 24 NPC + 事件触发器
 * （vehicle/state 仅承载前 16 个 obstacle，不足以覆盖 NOA 场景）。 */
static void on_scene_frame(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    const char* d = (const char*)((const uint8_t*)message_bus_message_data(msg));
    cJSON* root = monitor_cJSON_ParseLength(d, msg->data_size);
    if (!root) {
        static int parse_warn_count = 0;
        if (parse_warn_count++ < 3) {
            LOG_WARN("monitor", "scene/frame JSON parse failed (size=%u)",
                     (unsigned)msg->data_size);
        }
        return;
    }

    cJSON* scenario_name = cJSON_GetObjectItemCaseSensitive(root, "scenario_name");
    if (cJSON_IsString(scenario_name) && scenario_name->valuestring) {
        pthread_mutex_lock(&g.scene_frame_mutex);
        snprintf(g.scene_scenario_name, sizeof(g.scene_scenario_name), "%s",
                 scenario_name->valuestring);
        pthread_mutex_unlock(&g.scene_frame_mutex);
    }
    cJSON* lighting = cJSON_GetObjectItemCaseSensitive(root, "lighting");
    cJSON* weather = cJSON_GetObjectItemCaseSensitive(root, "weather");
    cJSON* visibility = cJSON_GetObjectItemCaseSensitive(root, "visibility_m");
    pthread_mutex_lock(&g.scene_frame_mutex);
    if (cJSON_IsString(lighting)) {
        snprintf(g.scene_lighting, sizeof(g.scene_lighting), "%s", lighting->valuestring);
    }
    if (cJSON_IsString(weather)) {
        snprintf(g.scene_weather, sizeof(g.scene_weather), "%s", weather->valuestring);
    }
    if (cJSON_IsNumber(visibility)) g.scene_visibility_m = visibility->valuedouble;

    /* traffic_density：每帧全量覆盖（含"本帧没有"→ enabled=0），使缓存始终等于
     * 最新一帧的声明，避免换场景后残留上一场景的 spawn 结论。 */
    cJSON* td = cJSON_GetObjectItemCaseSensitive(root, "traffic_density");
    if (td && cJSON_IsObject(td)) {
        cJSON* j_cpk  = cJSON_GetObjectItemCaseSensitive(td, "cars_per_km");
        cJSON* j_seg  = cJSON_GetObjectItemCaseSensitive(td, "route_segs");
        cJSON* j_sp   = cJSON_GetObjectItemCaseSensitive(td, "spawned");
        cJSON* j_nr   = cJSON_GetObjectItemCaseSensitive(td, "npc_route_spawned");
        cJSON* j_pf   = cJSON_GetObjectItemCaseSensitive(td, "pool_full");
        g.scene_td_enabled     = 1;
        g.scene_td_cars_per_km = cJSON_IsNumber(j_cpk) ? (int)j_cpk->valuedouble : 0;
        g.scene_td_route_segs  = cJSON_IsNumber(j_seg) ? (int)j_seg->valuedouble : 0;
        g.scene_td_spawned     = cJSON_IsNumber(j_sp)  ? (int)j_sp->valuedouble  : 0;
        g.scene_td_npc_route   = cJSON_IsNumber(j_nr)  ? (int)j_nr->valuedouble  : 0;
        g.scene_td_pool_full   = cJSON_IsBool(j_pf)    ? (cJSON_IsTrue(j_pf) ? 1 : 0) : 0;
    } else {
        g.scene_td_enabled     = 0;
        g.scene_td_cars_per_km = 0;
        g.scene_td_route_segs  = 0;
        g.scene_td_spawned     = 0;
        g.scene_td_npc_route   = 0;
        g.scene_td_pool_full   = 0;
    }

    /* NPC 行为（方向三）：变道完成次数，最新帧覆盖。 */
    cJSON* npc_obj = cJSON_GetObjectItemCaseSensitive(root, "npc");
    if (npc_obj && cJSON_IsObject(npc_obj)) {
        cJSON* j_lc = cJSON_GetObjectItemCaseSensitive(npc_obj, "lane_changes_completed");
        g.scene_npc_lc_completed = cJSON_IsNumber(j_lc) ? (int)j_lc->valuedouble : 0;
    } else {
        g.scene_npc_lc_completed = 0;
    }

    /* 初始化指纹（方向五）：字符串直接缓存（定长 16 hex）。 */
    cJSON* j_fp = cJSON_GetObjectItemCaseSensitive(root, "init_fingerprint");
    if (cJSON_IsString(j_fp) && j_fp->valuestring) {
        snprintf(g.scene_init_fingerprint, sizeof(g.scene_init_fingerprint),
                 "%s", j_fp->valuestring);
    } else {
        g.scene_init_fingerprint[0] = '\0';
    }
    cJSON* j_wlh = cJSON_GetObjectItemCaseSensitive(root, "world_layout_hash");
    if (cJSON_IsString(j_wlh) && j_wlh->valuestring) {
        snprintf(g.scene_world_layout_hash, sizeof(g.scene_world_layout_hash),
                 "%s", j_wlh->valuestring);
    } else {
        g.scene_world_layout_hash[0] = '\0';
    }
    pthread_mutex_unlock(&g.scene_frame_mutex);

    /* 缓存 road_network */
    cJSON* rn = cJSON_GetObjectItem(root, "road_network");
    if (rn) {
        char* rn_str = cJSON_PrintUnformatted(rn);
        if (rn_str) {
            size_t len = strlen(rn_str);
            if (len >= sizeof(g.scene_road_network_json)) {
                static int rn_truncate_warn = 0;
                if (rn_truncate_warn < 3) {
                    LOG_WARN("monitor", "scene_road_network_json truncated: %zu > %zu",
                             len, sizeof(g.scene_road_network_json) - 1);
                    rn_truncate_warn++;
                }
                len = sizeof(g.scene_road_network_json) - 1;
            }
            pthread_mutex_lock(&g.scene_frame_mutex);
            memcpy(g.scene_road_network_json, rn_str, len);
            g.scene_road_network_json[len] = '\0';
            pthread_mutex_unlock(&g.scene_frame_mutex);
            free(rn_str);
        }
    }

    /* 缓存 construction_zones（施工区几何，后端单一事实源）。
     * 与 road_network 同样处理：锁外生成字符串，锁内 memcpy。前端 ConstructionView
     * 优先消费此数组渲染施工区，取代旧的"道路末端 30m"自算逻辑。 */
    cJSON* czs = cJSON_GetObjectItem(root, "construction_zones");
    if (czs && cJSON_IsArray(czs)) {
        char* cz_str = cJSON_PrintUnformatted(czs);
        if (cz_str) {
            size_t len = strlen(cz_str);
            if (len >= sizeof(g.scene_construction_json)) {
                len = sizeof(g.scene_construction_json) - 1;
            }
            pthread_mutex_lock(&g.scene_frame_mutex);
            memcpy(g.scene_construction_json, cz_str, len);
            g.scene_construction_json[len] = '\0';
            pthread_mutex_unlock(&g.scene_frame_mutex);
            free(cz_str);
        }
    } else {
        pthread_mutex_lock(&g.scene_frame_mutex);
        g.scene_construction_json[0] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
    }

    cJSON* fzs = cJSON_GetObjectItem(root, "friction_zones");
    if (fzs && cJSON_IsArray(fzs)) {
        char* fz_str = cJSON_PrintUnformatted(fzs);
        if (fz_str) {
            size_t len = strlen(fz_str);
            if (len >= sizeof(g.scene_friction_json)) {
                len = sizeof(g.scene_friction_json) - 1;
            }
            pthread_mutex_lock(&g.scene_frame_mutex);
            memcpy(g.scene_friction_json, fz_str, len);
            g.scene_friction_json[len] = '\0';
            pthread_mutex_unlock(&g.scene_frame_mutex);
            free(fz_str);
        }
    } else {
        pthread_mutex_lock(&g.scene_frame_mutex);
        g.scene_friction_json[0] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
    }

    cJSON* pg = cJSON_GetObjectItem(root, "parking_goal");
    if (pg && cJSON_IsObject(pg)) {
        char* pg_str = cJSON_PrintUnformatted(pg);
        if (pg_str) {
            size_t len = strlen(pg_str);
            if (len >= sizeof(g.scene_parking_goal_json)) {
                len = sizeof(g.scene_parking_goal_json) - 1;
            }
            pthread_mutex_lock(&g.scene_frame_mutex);
            memcpy(g.scene_parking_goal_json, pg_str, len);
            g.scene_parking_goal_json[len] = '\0';
            pthread_mutex_unlock(&g.scene_frame_mutex);
            free(pg_str);
        }
    } else {
        pthread_mutex_lock(&g.scene_frame_mutex);
        g.scene_parking_goal_json[0] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
    }

    cJSON* po = cJSON_GetObjectItem(root, "park_out");
    if (po && cJSON_IsObject(po)) {
        char* po_str = cJSON_PrintUnformatted(po);
        if (po_str) {
            size_t len = strlen(po_str);
            if (len >= sizeof(g.scene_park_out_json)) {
                len = sizeof(g.scene_park_out_json) - 1;
            }
            pthread_mutex_lock(&g.scene_frame_mutex);
            memcpy(g.scene_park_out_json, po_str, len);
            g.scene_park_out_json[len] = '\0';
            pthread_mutex_unlock(&g.scene_frame_mutex);
            free(po_str);
        }
    } else {
        pthread_mutex_lock(&g.scene_frame_mutex);
        g.scene_park_out_json[0] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
    }

    cJSON* pslots = cJSON_GetObjectItem(root, "parking_slots");
    if (pslots && cJSON_IsArray(pslots)) {
        char* ps_str = cJSON_PrintUnformatted(pslots);
        if (ps_str) {
            size_t len = strlen(ps_str);
            if (len >= sizeof(g.scene_parking_slots_json)) {
                len = sizeof(g.scene_parking_slots_json) - 1;
            }
            pthread_mutex_lock(&g.scene_frame_mutex);
            memcpy(g.scene_parking_slots_json, ps_str, len);
            g.scene_parking_slots_json[len] = '\0';
            pthread_mutex_unlock(&g.scene_frame_mutex);
            free(ps_str);
        }
    } else {
        pthread_mutex_lock(&g.scene_frame_mutex);
        g.scene_parking_slots_json[0] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
    }

    cJSON* jfacs = cJSON_GetObjectItem(root, "facilities");
    if (jfacs && cJSON_IsArray(jfacs)) {
        char* f_str = cJSON_PrintUnformatted(jfacs);
        if (f_str) {
            size_t len = strlen(f_str);
            if (len >= sizeof(g.scene_facilities_json)) {
                len = sizeof(g.scene_facilities_json) - 1;
            }
            pthread_mutex_lock(&g.scene_frame_mutex);
            memcpy(g.scene_facilities_json, f_str, len);
            g.scene_facilities_json[len] = '\0';
            pthread_mutex_unlock(&g.scene_frame_mutex);
            free(f_str);
        }
    } else {
        pthread_mutex_lock(&g.scene_frame_mutex);
        g.scene_facilities_json[0] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
    }

    /* NOA Phase 2.2: 透传完整 entities 数组（不再过滤类型）。
     * 前端 vis/main.js 按 type 分发渲染：ego/NPC/pedestrian/tl/etc_gate/stop_line，
     * scn.obstacles (vehicle/state) 作为旧场景 fallback。
     *
     * P3 修复：整段 buffer 写入用 scene_frame_mutex 保护。on_scene_frame 在
     * 消息总线线程执行，export_dashboard_json 在主线程 cJSON_Parse 读同一
     * buffer。无锁时主线程可能读到 memcpy 写到一半的半新半旧 JSON，产生
     * "全 NPC 同时前移 ~200m" 的伪位移 → evaluator 误报 npc teleport FAIL。
     * 锁粒度：cJSON_PrintUnformatted 在锁外生成字符串（耗时与锁无关），
     * 仅 memcpy + NUL 写入在锁内，持锁时间 < 10μs。 */
    cJSON* entities = cJSON_GetObjectItem(root, "entities");
    if (entities && cJSON_IsArray(entities)) {
        char* ent_str = cJSON_PrintUnformatted(entities);
        char* ego_str = NULL;
        if (ent_str) {
            size_t len = strlen(ent_str);
            if (len >= sizeof(g.scene_entities_json)) {
                /* 截断告警：原静默截断会让 export_dashboard_json 内 cJSON_Parse
                 * 返回 NULL，前端 scene.entities 字段全部丢失。这里加 WARN
                 * 让运维可见，便于及时扩容缓冲区或减少 NPC 数量。 */
                static int truncate_warn_count = 0;
                if (truncate_warn_count < 3) {
                    LOG_WARN("monitor", "scene_entities_json truncated: %zu > %zu (entities will be dropped)",
                             len, sizeof(g.scene_entities_json) - 1);
                    truncate_warn_count++;
                }
                len = sizeof(g.scene_entities_json) - 1;
            }
            pthread_mutex_lock(&g.scene_frame_mutex);
            memcpy(g.scene_entities_json, ent_str, len);
            g.scene_entities_json[len] = '\0';
            pthread_mutex_unlock(&g.scene_frame_mutex);
            free(ent_str);
        }

        /* 从 entities 中提取 ego 实体（type="ego"），缓存完整 JSON 供
         * export_dashboard_json 使用。旧架构从 vehicle/state 提取 ego 数据，
         * 缺少 lights（转向灯/双闪/大灯）、brake、throttle、vx、vy 等字段，
         * 导致 3D 前端无法渲染 ego 车灯、刹车灯、油门动画。
         *
         * 新架构：scene/frame（scene_pub 模块）已包含完整 ego 实体，直接
         * 缓存后 export 时合并到 scene.ego，补充旧架构缺失字段。 */
        cJSON* entity;
        cJSON_ArrayForEach(entity, entities) {
            cJSON* type = cJSON_GetObjectItem(entity, "type");
            if (type && cJSON_IsString(type) && strcmp(type->valuestring, "ego") == 0) {
                ego_str = cJSON_PrintUnformatted(entity);
                break;
            }
        }
        if (ego_str) {
            size_t len = strlen(ego_str);
            if (len >= sizeof(g.scene_ego_json)) {
                static int ego_truncate_warn = 0;
                if (ego_truncate_warn < 3) {
                    LOG_WARN("monitor", "scene_ego_json truncated: %zu > %zu",
                             len, sizeof(g.scene_ego_json) - 1);
                    ego_truncate_warn++;
                }
                len = sizeof(g.scene_ego_json) - 1;
            }
            pthread_mutex_lock(&g.scene_frame_mutex);
            memcpy(g.scene_ego_json, ego_str, len);
            g.scene_ego_json[len] = '\0';
            pthread_mutex_unlock(&g.scene_frame_mutex);
            free(ego_str);
        }
    }

    /* 缓存仿真时间戳 t_us：前端 DeadReckon 用它做数据时间轴外推
     * （交付抖动解耦——SSE 到达墙钟抖 ±50ms 时,仿真时间轴仍严格均匀）。 */
    cJSON* tus = cJSON_GetObjectItem(root, "t_us");
    if (tus && cJSON_IsNumber(tus)) {
        g.scene_t_us = tus->valuedouble;
    }

    g.has_scene_frame = 1;
    cJSON_Delete(root);
}

static void cache_fusion_latency(double avg_us, double p50_us, double p99_us) {
    g.fusion_lat_avg_us = avg_us;
    g.fusion_lat_p50_us = p50_us;
    g.fusion_lat_p99_us = p99_us;
    if (g.pem_runtime_open) {
        const double values[PEM_RECORD_VALUE_COUNT] = {
            avg_us, p50_us, p99_us, 0.0, 0.0, 0.0, 0.0, 0.0
        };
        pem_runtime_update_metric(&g.pem_runtime, PEM_RECORD_TOPIC, 0,
                                  clock_now_us(), clock_now_realtime_us(),
                                  "latency:fusion", values, false);
    }
}

static void on_fusion_latency(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */

    /* Try binary deserialization (serializer path) */
    {
        LatencyReport lr;
        if (LatencyReport_deserialize(&lr, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) == 0) {
            cache_fusion_latency(lr.avg_us, lr.p50_us, lr.p99_us);
            return;
        }
    }

    /* Fallback: text JSON parsing */
    const char* d = (const char*)((const uint8_t*)message_bus_message_data(msg));
    cJSON* root = monitor_cJSON_Parse(d);
    if (root) {
        cJSON* item;
        double avg_us = g.fusion_lat_avg_us;
        double p50_us = g.fusion_lat_p50_us;
        double p99_us = g.fusion_lat_p99_us;
        if ((item = cJSON_GetObjectItem(root, "avg_us")) && cJSON_IsNumber(item))
            avg_us = item->valuedouble;
        if ((item = cJSON_GetObjectItem(root, "p50_us")) && cJSON_IsNumber(item))
            p50_us = item->valuedouble;
        if ((item = cJSON_GetObjectItem(root, "p99_us")) && cJSON_IsNumber(item))
            p99_us = item->valuedouble;
        cache_fusion_latency(avg_us, p50_us, p99_us);
        cJSON_Delete(root);
    }
}

/* §11.1: CTE 监控回调 — 从 control/cte JSON topic 解析横向跟踪误差 */
static void on_control_cte(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */

    cJSON* root = monitor_cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (root) {
        cJSON* item = cJSON_GetObjectItem(root, "cte");
        if (cJSON_IsNumber(item)) g.latest_cte = item->valuedouble;
        cJSON_Delete(root);
    }
}

/* ── behavior/state 订阅 — 缓存行为规划状态 ── */
static void on_behavior_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;  /* data 是定长数组，永不为 NULL；空载由 data_size 判定 */
    size_t copy = msg->data_size;
    if (copy >= sizeof(g.behavior_state_json)) copy = sizeof(g.behavior_state_json) - 1;
    pthread_mutex_lock(&g.debug_cache_mutex);
    memcpy(g.behavior_state_json, ((const uint8_t*)message_bus_message_data(msg)), copy);
    g.behavior_state_json[copy] = '\0';
    pthread_mutex_unlock(&g.debug_cache_mutex);
}

/* L3-P1：ODD 状态（odd/state）与 TOR 状态（tor/state）——透传到 metrics.odd/tor。 */
static void on_odd_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    size_t copy = msg->data_size;
    if (copy >= sizeof(g.odd_state_json)) copy = sizeof(g.odd_state_json) - 1;
    memcpy(g.odd_state_json, ((const uint8_t*)message_bus_message_data(msg)), copy);
    g.odd_state_json[copy] = '\0';
}

static void on_tor_state(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    size_t copy = msg->data_size;
    if (copy >= sizeof(g.tor_state_json)) copy = sizeof(g.tor_state_json) - 1;
    memcpy(g.tor_state_json, ((const uint8_t*)message_bus_message_data(msg)), copy);
    g.tor_state_json[copy] = '\0';
}

/* ── control/debug 订阅 — 缓存控制层横向调试数据 ── */
static void on_control_debug(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    size_t copy = msg->data_size;
    if (copy >= sizeof(g.control_debug_json)) copy = sizeof(g.control_debug_json) - 1;
    pthread_mutex_lock(&g.debug_cache_mutex);
    memcpy(g.control_debug_json, ((const uint8_t*)message_bus_message_data(msg)), copy);
    g.control_debug_json[copy] = '\0';
    pthread_mutex_unlock(&g.debug_cache_mutex);
}

/* ── planning/debug 订阅 — 缓存规划层横向调试数据 ── */
static void on_planning_debug(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    size_t copy = msg->data_size;
    if (copy >= sizeof(g.planning_debug_json)) copy = sizeof(g.planning_debug_json) - 1;
    char local[sizeof(g.planning_debug_json)];
    pthread_mutex_lock(&g.debug_cache_mutex);
    memcpy(g.planning_debug_json, ((const uint8_t*)message_bus_message_data(msg)), copy);
    g.planning_debug_json[copy] = '\0';
    memcpy(local, g.planning_debug_json, copy + 1);
    pthread_mutex_unlock(&g.debug_cache_mutex);

    cJSON* pd = monitor_cJSON_Parse(local);
    if (!pd) return;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(pd, "driver_mode");
    if (cJSON_IsString(item) && item->valuestring) {
        snprintf(g.driver_mode, sizeof(g.driver_mode), "%s", item->valuestring);
    }
    item = cJSON_GetObjectItemCaseSensitive(pd, "route_lane");
    if (cJSON_IsNumber(item)) {
        g.route_lane = (int)item->valuedouble;
    }
    cJSON_Delete(pd);
}

/* ── fusion/localization 订阅 — 缓存定位完整性字段（L3-P2） ──
 * 只保留 loc_* / gated_* / diverged / innovation 这几个诊断量：拓扑 JSON 已有
 * lane_match（车道级）与 scene.ego（真值），此处补的是"定位**可信度**"，
 * 这正是 P2 冗余要断言的对象。 */
static void on_fusion_localization(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    cJSON* src = monitor_cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!src) return;
    cJSON* out = cJSON_CreateObject();
    static const char* keys[] = {
        "loc_trustworthy", "loc_critical", "loc_reasons", "loc_mode",
        "gated_count", "gated_ratio", "diverged", "innovation",
        "cov_xx", "cov_yy", "cov_vv", "cov_hh", "cov_yyaw",
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        cJSON* it = cJSON_GetObjectItemCaseSensitive(src, keys[i]);
        if (it) cJSON_AddItemToObject(out, keys[i], cJSON_Duplicate(it, 1));
    }
    char* txt = cJSON_PrintUnformatted(out);
    if (txt) {
        pthread_mutex_lock(&g.debug_cache_mutex);
        snprintf(g.localization_json, sizeof(g.localization_json), "%s", txt);
        pthread_mutex_unlock(&g.debug_cache_mutex);
        free(txt);
    }
    cJSON_Delete(out);
    cJSON_Delete(src);
}

/* ── localization/lane_match 订阅 — 缓存车道级定位（诊断透传） ── */
static void on_lane_match(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    size_t copy = msg->data_size;
    if (copy >= sizeof(g.lane_match_json)) copy = sizeof(g.lane_match_json) - 1;
    pthread_mutex_lock(&g.debug_cache_mutex);
    memcpy(g.lane_match_json, ((const uint8_t*)message_bus_message_data(msg)), copy);
    g.lane_match_json[copy] = '\0';
    pthread_mutex_unlock(&g.debug_cache_mutex);
}

/* ── perception/lanes 订阅 — 缓存感知车道线（诊断透传） ── */
static void on_perceived_lanes(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    size_t copy = msg->data_size;
    if (copy >= sizeof(g.perceived_lanes_json)) copy = sizeof(g.perceived_lanes_json) - 1;
    pthread_mutex_lock(&g.debug_cache_mutex);
    memcpy(g.perceived_lanes_json, ((const uint8_t*)message_bus_message_data(msg)), copy);
    g.perceived_lanes_json[copy] = '\0';
    pthread_mutex_unlock(&g.debug_cache_mutex);
}

/* ── perception/traversability 订阅 — 缓存占用栅格（诊断透传 → scene.occupancy） ── */
static void on_traversability(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    size_t copy = msg->data_size;
    if (copy >= sizeof(g.traversability_json)) copy = sizeof(g.traversability_json) - 1;
    pthread_mutex_lock(&g.debug_cache_mutex);
    memcpy(g.traversability_json, ((const uint8_t*)message_bus_message_data(msg)), copy);
    g.traversability_json[copy] = '\0';
    pthread_mutex_unlock(&g.debug_cache_mutex);
}

static void on_safety_evidence(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg || msg->data_size == 0) return;

    /* 只接受合法 JSON；缓存压缩后的完整对象，避免任何未验证 topic payload
     * 混入 dashboard/evaluator 证据链。 */
    cJSON* evidence = monitor_cJSON_ParseLength((const char*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size);
    if (!evidence) return;
    char* compact = cJSON_PrintUnformatted(evidence);
    cJSON_Delete(evidence);
    if (!compact) return;

    size_t len = strlen(compact);
    if (len >= sizeof(g.safety_evidence_json)) {
        LOG_WARN("monitor", "safety evidence too large: %zu bytes", len);
        free(compact);
        return;
    }
    pthread_mutex_lock(&g.safety_evidence_mutex);
    memcpy(g.safety_evidence_json, compact, len + 1);
    g.has_safety_evidence = 1;
    pthread_mutex_unlock(&g.safety_evidence_mutex);
    free(compact);
}

/* JSON 标量提取辅助（json_extract_double / json_extract_int / json_extract_string）
 * 已迁移至共享工具 include/json_extract.h，避免与其他模块（如
 * src/algorithms/nuscenes_loader.c）各自维护一份不一致的实现。 */

/* 从 discovery 拓扑写出 nodes 数组 (多进程模式回退路径)。
 *
 * 单进程 (dlopen) 模式下所有节点共享同一个 DiscoveryManager, 拓扑里只有一个
 * 聚合节点 "flow_launcher"; 此时 flowengine/node_info 广播能覆盖全部节点, 走
 * 方案B。但多进程模式下每个节点是独立进程 + 独立 discovery, node_info 广播只在
 * 本进程 bus 内可见 (不跨进程), 于是 monitor 只能看到自己 → 拓扑图只有一个节点。
 *
 * discovery 通过 UDP 组播天然跨进程共享全网拓扑, 因此当 node_info 广播数不足以
 * 覆盖 discovery 已知的节点数时, 改用 discovery 拓扑构建 nodes 数组, 输出与
 * node_announce_self 相同的 JSON 形状。返回写出的节点数。 */
static int emit_nodes_from_discovery(cJSON* nodes_arr, const TopologyGraph* g_topo) {
    int written = 0;
    for (uint32_t i = 0; i < g_topo->node_count; i++) {
        const NodeInfo* n = &g_topo->nodes[i];
        if (!n->alive) continue;
        cJSON* node = cJSON_CreateObject();
        cJSON_AddStringToObject(node, "name", n->name);
        cJSON_AddStringToObject(node, "version", "");
        cJSON_AddStringToObject(node, "description", "");
        cJSON_AddNumberToObject(node, "pid", (double)n->pid);
        cJSON_AddTrueToObject(node, "alive");
        cJSON* topics = cJSON_AddArrayToObject(node, "topics");
        for (uint32_t j = 0; j < n->topic_count; j++) {
            bool is_pub = (n->topics[j].capabilities & CAP_PUBLISHER) != 0;
            bool is_sub = (n->topics[j].capabilities & CAP_SUBSCRIBER) != 0;
            const char* role = is_pub && is_sub ? "pubsub" : (is_pub ? "pub" : "sub");
            cJSON* t = cJSON_CreateObject();
            cJSON_AddStringToObject(t, "topic", n->topics[j].topic);
            cJSON_AddStringToObject(t, "role", role);
            cJSON_AddNumberToObject(t, "caps", (double)n->topics[j].capabilities);
            cJSON_AddItemToArray(topics, t);
        }
        cJSON_AddItemToArray(nodes_arr, node);
        written++;
    }
    return written;
}

/* ── 导出 JSON 到 state_file ──────────────────────────────── */

/* 进程级快照缓存（export_dashboard_json 1Hz 节流复用）。文件级 static
 * 而非函数内 static：monitor_cleanup 必须能 free 它——函数内 static
 * 指针在插件 dlclose 后不可达，592896B（32×18528）被 LeakSanitizer
 * 报为退出泄漏（ASAN smoke 实测）。export 只在 monitor_execute 线程
 * 调用，cleanup 在 task_stop join 该线程之后释放，无并发。 */
static SysMonitorProcSnapshot* psnaps = NULL;
static int pproc_count = 0;
static uint64_t psnaps_last_scan_us = 0;

static void export_dashboard_json(void) {
    uint64_t now_realtime_us = clock_now_realtime_us();
    double timestamp = (double)(now_realtime_us / 1000000ULL)
                     + (double)(now_realtime_us % 1000000ULL) / 1000000.0;

    /* 收集指标：本进程 bus stats + 跨进程聚合（stats bridge）。
     * 多进程部署下，monitor_node 自己的 bus 几乎无业务消息，bus stats ≈ 0；
     * 必须聚合其它进程（fusion/perception/planning/control/...）经 stats bridge
     * 上报的统计，dashboard 才能反映全局真实吞吐，否则 charts 恒为 0。 */
    uint64_t pub = 0, del = 0, drop = 0;
    if (g.bus) message_bus_get_stats(g.bus, &pub, &del, &drop);

    /* 聚合远程进程的 bus 统计（先过期扫描，死源不聚合） */
    int remote_active = 0;
    uint64_t remote_expired = 0, remote_rejected = 0;
    pthread_mutex_lock(&g.remote_stats_mutex);
    remote_active = remote_stats_prune_locked(clock_now_monotonic_wall_us());
    for (int i = 0; i < g.remote_stats_count; i++) {
        if (!g.remote_stats[i].valid) continue;
        pub  += g.remote_stats[i].pkt.bus_pub;
        del  += g.remote_stats[i].pkt.bus_del;
        drop += g.remote_stats[i].pkt.bus_drop;
    }
    remote_expired = g.remote_stats_expired;
    remote_rejected = g.remote_stats_rejected;
    pthread_mutex_unlock(&g.remote_stats_mutex);

    TransportStats ts;
    memset(&ts, 0, sizeof(ts));
    if (g.transport) transport_get_stats(g.transport, &ts);

    int task_count = 0;
    if (g.scheduler) task_count = scheduler_task_count(g.scheduler);

    /* 系统与拓扑指标变化慢，1Hz 足够展示。旧实现随 dashboard 10Hz 全扫
     * /proc + 全量导出 discovery/registry，monitor 单帧约 26ms，与 planning
     * 周期重叠时形成明显 CPU 尖峰。动态 scene/trajectory 仍保持 10Hz。 */
    uint64_t slow_now_us = clock_now_monotonic_wall_us();
    if (g.slow_metrics_last_wall_us == 0 ||
        slow_now_us - g.slow_metrics_last_wall_us >= 1000000ULL) {
        g.slow_metrics_last_wall_us = slow_now_us;
        if (g.sysmon) sysmonitor_snapshot(g.sysmon, &g.sysmon_cache);
        char* fresh_registry = flow_registry_export_json();
        if (fresh_registry) {
            free(g.registry_json_cache);
            g.registry_json_cache = fresh_registry;
        }
    }
    char vehicle_state_snap[sizeof(g.latest_vehicle_state)];
    pthread_mutex_lock(&g.vehicle_state_mutex);
    size_t vs_len = strnlen(g.latest_vehicle_state, sizeof(g.latest_vehicle_state) - 1);
    memcpy(vehicle_state_snap, g.latest_vehicle_state, vs_len);
    vehicle_state_snap[vs_len] = '\0';
    pthread_mutex_unlock(&g.vehicle_state_mutex);
    char safety_evidence_snap[sizeof(g.safety_evidence_json)];
    pthread_mutex_lock(&g.safety_evidence_mutex);
    size_t evidence_len = strnlen(g.safety_evidence_json,
                                  sizeof(g.safety_evidence_json) - 1);
    memcpy(safety_evidence_snap, g.safety_evidence_json, evidence_len);
    safety_evidence_snap[evidence_len] = '\0';
    int has_safety_evidence = g.has_safety_evidence;
    pthread_mutex_unlock(&g.safety_evidence_mutex);

    /* ── Build cJSON tree ── */
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "self", "flow_launcher");
    cJSON_AddNumberToObject(root, "timestamp", timestamp);

    /* nodes 数组来源:
     *  - 单进程 (dlopen): 各节点广播的 flowengine/node_info (方案B, 含 version/desc)
     *  - 多进程 (fork+exec): node_info 不跨进程, 回退到 discovery 跨进程拓扑
     * 判据: discovery 已知的存活节点数 > 收到的 node_info 广播数, 说明有节点的
     *       自描述广播没能抵达 monitor (多进程), 改用 discovery 补全拓扑。 */
    const TopologyGraph* topo = g.discovery ? discovery_get_topology(g.discovery) : NULL;
    int disc_alive = 0;
    if (topo) {
        for (uint32_t i = 0; i < topo->node_count; i++)
            if (topo->nodes[i].alive) disc_alive++;
    }

    cJSON* nodes = cJSON_AddArrayToObject(root, "nodes");
    /* 显式暴露截断计数：nodes 数组不完整时下游能区分「拓扑就这么多节点」
     * 和「还有节点被容量上限吃掉了」，不必再去猜。 */
    if (g.node_info_dropped > 0) {
        cJSON_AddNumberToObject(root, "nodes_dropped", g.node_info_dropped);
    }
    if (topo && disc_alive > g.node_info_count) {
        emit_nodes_from_discovery(nodes, topo);
        /* discovery 拓扑不含本节点自身 (self 只广播 my_topics, 不进自己的
         * topology)。补上 monitor 收到的本地 node_info 广播 (通常就是它自己),
         * 按 name 去重, 使拓扑图包含 monitor 节点。 */
        for (int i = 0; i < g.node_info_count; i++) {
            char nm[64] = "";
            json_extract_string(g.node_info_json[i], "name", nm, sizeof(nm));
            bool dup = false;
            for (uint32_t k = 0; nm[0] && k < topo->node_count; k++) {
                if (topo->nodes[k].alive && strcmp(topo->nodes[k].name, nm) == 0) {
                    dup = true; break;
                }
            }
            if (!dup) {
                cJSON* ni = monitor_cJSON_Parse(g.node_info_json[i]);
                if (ni) cJSON_AddItemToArray(nodes, ni);
            }
        }
    } else {
        for (int i = 0; i < g.node_info_count; i++) {
            cJSON* ni = monitor_cJSON_Parse(g.node_info_json[i]);
            if (ni) cJSON_AddItemToArray(nodes, ni);
        }
    }

    /* ── 进程级快照：枚举全网存活节点 + 自身，采集每进程 CPU/RSS/线程 ── */
    /* 进程级快照数组放堆：每进程可含 SYSMON_PROC_THREADS 个线程，栈上会偏大。
     * 节流到 ~1Hz：/proc 全量进程+线程扫描耗时数 ms，20Hz 采集会把导出周期
     * 从 50ms 拖到 ~56ms，与 scene 20Hz 产生拍频混叠（前端 ego 顿挫根因），
     * perf 面板 1Hz 刷新足够；非扫描周期复用上次快照缓存。 */
    if (!psnaps) {
        /* 堆分配失败则本周期跳过进程级采集，下周期重试 */
        psnaps = (SysMonitorProcSnapshot*)calloc(
            SYSMON_MAX_PROCS, sizeof(SysMonitorProcSnapshot));
    }
    uint64_t psnaps_now_us = clock_now_us();
    bool psnaps_scan = psnaps && g.sysmon &&
        (psnaps_last_scan_us == 0 ||
         psnaps_now_us - psnaps_last_scan_us >= 1000000ULL);
    if (psnaps_scan) {
        psnaps_last_scan_us = psnaps_now_us;
        pid_t      ppids[SYSMON_MAX_PROCS];
        const char* pnames[SYSMON_MAX_PROCS];
        char       namebuf[SYSMON_MAX_PROCS][SYSMON_PROC_NAME_MAX];
        int        np = 0;
        /* 从 discovery 拓扑收集存活节点 */
        if (topo) {
            for (uint32_t i = 0; i < topo->node_count && np < SYSMON_MAX_PROCS; i++) {
                const NodeInfo* nn = &topo->nodes[i];
                if (!nn->alive || nn->pid <= 0) continue;
                ppids[np] = nn->pid;
                snprintf(namebuf[np], sizeof(namebuf[np]), "%s", nn->name);
                pnames[np] = namebuf[np];
                np++;
            }
        }
        /* 补上自身（monitor_node 进程），避免 topology 不含自身时漏采集 */
        pid_t self = getpid();
        bool has_self = false;
        for (int i = 0; i < np; i++) if (ppids[i] == self) { has_self = true; break; }
        if (!has_self && np < SYSMON_MAX_PROCS) {
            ppids[np] = self;
            snprintf(namebuf[np], sizeof(namebuf[np]), "monitor_node");
            pnames[np] = namebuf[np];
            np++;
        }
        if (np <= 1) {
            /* 单进程(dlopen)模式：discovery 拓扑采不到独立进程（所有节点
             * 在 flow_launcher 一个进程里的线程里）。改以"节点线程作进程"
             * 输出，让 perf 面板按 AD 节点展示真实 CPU 占用。 */
            pproc_count = sysmonitor_proc_thread_snapshots(g.sysmon, psnaps,
                                                           SYSMON_MAX_PROCS);
            if (pproc_count < 0) pproc_count = 0;
        } else if (np > 0) {
            pproc_count = sysmonitor_proc_snapshot(g.sysmon, ppids, pnames, np,
                                                   psnaps, SYSMON_MAX_PROCS);
            if (pproc_count < 0) pproc_count = 0;
        }
    }

    /* ── metrics sub-object ── */
    cJSON* metrics = cJSON_AddObjectToObject(root, "metrics");
    /* 方向一：BEV 影子观测（count / age）。评估器据此与 scene 真值对比。 */
    {
        pthread_mutex_lock(&g.bev_mutex);
        const int bev_count = g.bev_count;
        const uint64_t bev_us = g.bev_last_us;
        pthread_mutex_unlock(&g.bev_mutex);
        cJSON* bev = cJSON_AddObjectToObject(metrics, "bev");
        cJSON_AddNumberToObject(bev, "count", (double)bev_count);
        cJSON_AddNumberToObject(bev, "age_ms",
            bev_us ? (double)(clock_now_us() - bev_us) / 1000.0 : -1.0);
    }

    cJSON* bus_o = cJSON_AddObjectToObject(metrics, "bus");
    cJSON_AddNumberToObject(bus_o, "published", (double)pub);
    cJSON_AddNumberToObject(bus_o, "delivered", (double)del);
    cJSON_AddNumberToObject(bus_o, "dropped", (double)drop);

    /* remote 聚合新鲜度可见：活跃源/过期/拒收计数随 dashboard
     * 导出，死源消失与畸形包拒收不再静默。 */
    cJSON* remote_o = cJSON_AddObjectToObject(metrics, "remote_stats");
    cJSON_AddNumberToObject(remote_o, "active_sources", remote_active);
    cJSON_AddNumberToObject(remote_o, "expired_total", (double)remote_expired);
    cJSON_AddNumberToObject(remote_o, "rejected_total", (double)remote_rejected);
    cJSON_AddNumberToObject(remote_o, "stale_sec",
                            monitor_remote_stats_stale_sec());

    cJSON* transport_o = cJSON_AddObjectToObject(metrics, "transport");
    cJSON_AddNumberToObject(transport_o, "local_pub", (double)ts.local_published);
    cJSON_AddNumberToObject(transport_o, "remote_pub", (double)ts.remote_published);

    cJSON* sched_o = cJSON_AddObjectToObject(metrics, "scheduler");
    cJSON_AddNumberToObject(sched_o, "tasks", task_count);
    cJSON_AddStringToObject(sched_o, "mode", "CHOREO");

    /* 融合延迟 */
    cJSON* lat_o = cJSON_AddObjectToObject(metrics, "latency");
    cJSON_AddNumberToObject(lat_o, "avg_us", g.fusion_lat_avg_us);
    cJSON_AddNumberToObject(lat_o, "p50_us", g.fusion_lat_p50_us);
    cJSON_AddNumberToObject(lat_o, "p99_us", g.fusion_lat_p99_us);

    /* NOA 驾驶模式 (来自 planning/trajectory)，未收到数据前默认 "NA:READY" */
    cJSON_AddStringToObject(metrics, "driver_mode",
                            g.driver_mode[0] ? g.driver_mode : "NA:READY");
    cJSON_AddNumberToObject(metrics, "route_lane", g.route_lane);

    if (has_safety_evidence && safety_evidence_snap[0]) {
        cJSON* evidence = monitor_cJSON_Parse(safety_evidence_snap);
        if (evidence) cJSON_AddItemToObject(metrics, "safety_evidence", evidence);
    }

    /* L3-P1：ODD / TOR 状态（供评估器断言 + FlowBoard L3 面板）*/
    if (g.odd_state_json[0]) {
        cJSON* od = monitor_cJSON_Parse(g.odd_state_json);
        if (od) cJSON_AddItemToObject(metrics, "odd", od);
    }
    if (g.tor_state_json[0]) {
        cJSON* tr = monitor_cJSON_Parse(g.tor_state_json);
        if (tr) cJSON_AddItemToObject(metrics, "tor", tr);
    }

    /* L3-P2：降级路径可观测性。
     *
     * 此前 degrade 状态**只写 PEM**（见下方 pem/degrade_event 发布点），拓扑
     * JSON 里没有任何字段 → 评估器/CI 无法断言"某类故障是否走了预期降级路径"，
     * P2 的放行条件「每类注入故障都有可观测的降级路径」在验收层面是空的。
     * 这里把 degrade 等级/原因码（稳定字符串）+ 逐节点心跳健康导出到
     * metrics.degrade，让 Black-box 门禁能按名字断言。 */
    {
        const int64_t now_ms = (int64_t)(clock_now_monotonic_wall_us() / 1000ULL); /* 与 supervisor 心跳同一时基 */
        DegradeState ds_snap;
        degrade_snapshot(&ds_snap);  /* 自洽投影，证据面不撕裂 */
        const DegradeState* ds = &ds_snap;
        const int lvl = (int)ds->degrade_level;
        cJSON* dg = cJSON_AddObjectToObject(metrics, "degrade");
        cJSON_AddNumberToObject(dg, "level", lvl);
        cJSON_AddNumberToObject(dg, "reason", (int)ds->degrade_reason);
        cJSON_AddStringToObject(dg, "reason_name",
                                degrade_reason_name((int)ds->degrade_reason));
        cJSON_AddBoolToObject(dg, "active", lvl > DEGRADE_L0);
        cJSON_AddNumberToObject(dg, "timestamp_ms", (double)ds->degrade_timestamp_ms);

        /* 逐节点心跳健康：按 name 断言"哪个节点掉线导致了这次降级"。 */
        DegradeNodeHealth nodes[DEGRADE_MAX_NODES];
        const int n = degrade_supervisor_node_health(nodes, DEGRADE_MAX_NODES, now_ms);
        cJSON* jnodes = cJSON_AddArrayToObject(dg, "nodes");
        int timed_out_count = 0;
        for (int i = 0; i < n; i++) {
            if (nodes[i].timed_out) timed_out_count++;
            cJSON* jo = cJSON_CreateObject();
            cJSON_AddStringToObject(jo, "name", nodes[i].name);
            cJSON_AddNumberToObject(jo, "age_ms", (double)nodes[i].age_ms);
            cJSON_AddBoolToObject(jo, "timed_out", nodes[i].timed_out);
            cJSON_AddBoolToObject(jo, "lost", nodes[i].lost);
            cJSON_AddBoolToObject(jo, "expected", nodes[i].expected);
            cJSON_AddBoolToObject(jo, "seen", nodes[i].seen);
            cJSON_AddItemToArray(jnodes, jo);
        }
        cJSON_AddNumberToObject(dg, "timed_out_count", timed_out_count);
        cJSON_AddNumberToObject(dg, "node_count", n);
    }

    /* L3-P2：故障注入回读。
     *
     * 为什么必须导出：门禁要能区分「注入生效但降级路径没走到」与「注入压根
     * 没生效（配置写错/规则没匹配上）」。前者是 L3 缺陷，后者是测试基础设施
     * 缺陷，混在一起会把"没测到"误报成"通过"或反之。
     * 用**实测丢弃计数**而不是只看配置：计数为 0 说明规则没命中任何发布。 */
    if (fault_inject_enabled()) {
        cJSON* fi = cJSON_AddObjectToObject(metrics, "fault_inject");
        cJSON_AddBoolToObject(fi, "enabled", true);
        cJSON_AddNumberToObject(fi, "rule_count", fault_inject_rule_count());
        cJSON_AddNumberToObject(fi, "dropped", (double)fault_inject_dropped_count());
        cJSON* jrules = cJSON_AddArrayToObject(fi, "rules");
        for (int i = 0; i < fault_inject_rule_count(); i++) {
            FaultInjectRule r;
            if (!fault_inject_get_rule(i, &r)) continue;
            cJSON* jr = cJSON_CreateObject();
            cJSON_AddStringToObject(jr, "topic", r.topic);
            cJSON_AddNumberToObject(jr, "after_ms", (double)r.start_after_us / 1000.0);
            cJSON_AddNumberToObject(jr, "duration_ms", (double)r.duration_us / 1000.0);
            cJSON_AddItemToArray(jrules, jr);
        }
    }

    /* 行为规划状态 */
    char behavior_buf[sizeof(g.behavior_state_json)];
    pthread_mutex_lock(&g.debug_cache_mutex);
    memcpy(behavior_buf, g.behavior_state_json, sizeof(behavior_buf));
    pthread_mutex_unlock(&g.debug_cache_mutex);
    if (behavior_buf[0]) {
        cJSON* bs = monitor_cJSON_Parse(behavior_buf);
        if (bs) {
            cJSON_AddItemToObject(metrics, "behavior", bs);
        } else {
            /* 诊断：JSON 解析失败时记录 buffer 前 80 字节 */
            static int _beh_parse_warn = 0;
            if (_beh_parse_warn < 3) {
                LOG_WARN("monitor", "behavior_state_json cJSON_Parse failed (first 80: %.80s)",
                         behavior_buf);
                _beh_parse_warn++;
            }
        }
    } else {
        static int _beh_empty_warn = 0;
        if (_beh_empty_warn < 3) {
            LOG_WARN("monitor", "behavior_state_json[0] == 0 — buffer empty");
            _beh_empty_warn++;
        }
    }

    /* 控制层 debug（横向控制链全链路变量） */
    char control_buf[sizeof(g.control_debug_json)];
    pthread_mutex_lock(&g.debug_cache_mutex);
    memcpy(control_buf, g.control_debug_json, sizeof(control_buf));
    pthread_mutex_unlock(&g.debug_cache_mutex);
    if (control_buf[0]) {
        cJSON* cd = monitor_cJSON_Parse(control_buf);
        if (cd) {
            cJSON_AddItemToObject(metrics, "control_debug", cd);
        }
    }

    /* 规划层 debug（Frenet规划全链路变量） */
    char planning_buf[sizeof(g.planning_debug_json)];
    pthread_mutex_lock(&g.debug_cache_mutex);
    memcpy(planning_buf, g.planning_debug_json, sizeof(planning_buf));
    pthread_mutex_unlock(&g.debug_cache_mutex);
    if (planning_buf[0]) {
        cJSON* pd = monitor_cJSON_Parse(planning_buf);
        if (pd) {
            cJSON_AddItemToObject(metrics, "planning_debug", pd);
        }
    }

    /* 车道级定位（权威 Frenet 解算 vs vehicle/state 快照的漂移，诊断）
     * 下面三个缓存也必须带锁拷贝：回调线程写、主循环读，半写 JSON 会被
     * cJSON_Parse→strtod 读到畸形数字并触发 glibc SIGABRT
     * （strtod_l.c:1496 numsize==1 && n<d，城市 12 目标长跑实测）。 */
    char lm_buf[sizeof(g.lane_match_json)];
    pthread_mutex_lock(&g.debug_cache_mutex);
    memcpy(lm_buf, g.lane_match_json, sizeof(lm_buf));
    pthread_mutex_unlock(&g.debug_cache_mutex);
    if (lm_buf[0]) {
        cJSON* lm = monitor_cJSON_Parse(lm_buf);
        if (lm) {
            cJSON_AddItemToObject(metrics, "lane_match", lm);
        }
    }

    /* L3-P2：定位完整性（fusion/localization 的 loc_* 诊断量） */
    char lz_buf[sizeof(g.localization_json)];
    pthread_mutex_lock(&g.debug_cache_mutex);
    memcpy(lz_buf, g.localization_json, sizeof(lz_buf));
    pthread_mutex_unlock(&g.debug_cache_mutex);
    if (lz_buf[0]) {
        cJSON* lz = monitor_cJSON_Parse(lz_buf);
        if (lz) {
            cJSON_AddItemToObject(metrics, "localization", lz);
        }
    }

    /* 感知车道线（沙箱 lane_detection 的合成边界，诊断透传）。
     * 前端用它画"感知实际输出了什么"，与地图/启发式标线对账。 */
    char pl_buf[sizeof(g.perceived_lanes_json)];
    pthread_mutex_lock(&g.debug_cache_mutex);
    memcpy(pl_buf, g.perceived_lanes_json, sizeof(pl_buf));
    pthread_mutex_unlock(&g.debug_cache_mutex);
    if (pl_buf[0]) {
        cJSON* pl = monitor_cJSON_Parse(pl_buf);
        if (pl) {
            cJSON_AddItemToObject(metrics, "perceived_lanes", pl);
        }
    }

    /* 占用栅格（traversability 真 FREE/OCCUPIED/UNKNOWN，诊断透传）。
     * 带锁拷贝再解析，避免半写 JSON 进 strtod（同 lane_match 教训）。 */
    char tv_buf[sizeof(g.traversability_json)];
    pthread_mutex_lock(&g.debug_cache_mutex);
    memcpy(tv_buf, g.traversability_json, sizeof(tv_buf));
    pthread_mutex_unlock(&g.debug_cache_mutex);
    if (tv_buf[0]) {
        cJSON* tv = monitor_cJSON_Parse(tv_buf);
        if (tv) {
            cJSON_AddItemToObject(metrics, "occupancy", tv);
        }
    }

    /* ── 流水线端到端延迟 ── */
    {
        uint64_t _now = clock_now_us();
        cJSON* pl = cJSON_AddObjectToObject(metrics, "pipeline_latency");
        cJSON_AddNumberToObject(pl, "perception_age_ms",
            g.last_perception_us > 0 ? (double)(_now - g.last_perception_us) / 1000.0 : -1.0);
        cJSON_AddNumberToObject(pl, "planning_age_ms",
            g.last_planning_us > 0 ? (double)(_now - g.last_planning_us) / 1000.0 : -1.0);
    }

    /* Topic 统计：合并本进程 + 跨进程（stats bridge）。
     * 同名 topic 跨进程累加 pub/del/drop，freq 取最大值（代表发布频率），
     * subs 取最大值。这样 dashboard 的 charts 能看到全局真实吞吐。 */
    struct { char topic[64]; uint64_t pub, del, drop, lat_us; double freq; uint32_t subs; int has_lat; } merged[64];
    int merged_n = 0;

    /* 先放入本进程 topics */
    TopicStats tstats[64];
    int nt = g.bus ? message_bus_get_all_topic_stats(g.bus, tstats, 64) : 0;
    for (int ti = 0; ti < nt && merged_n < 64; ti++) {
        /* 显式定长拷贝：merged[].topic 与 tstats[].topic 均 char[64]。snprintf 的
         * "%s" 触发 -Wformat-truncation 误报（GCC 无法证明源串有界），改用 strnlen+
         * memcpy 显式定界，语义等价且无告警。 */
        size_t tl = strnlen(tstats[ti].topic, sizeof(merged[merged_n].topic) - 1);
        memcpy(merged[merged_n].topic, tstats[ti].topic, tl);
        merged[merged_n].topic[tl] = '\0';
        merged[merged_n].pub  = tstats[ti].publish_count;
        merged[merged_n].del  = tstats[ti].deliver_count;
        merged[merged_n].drop = tstats[ti].drop_count;
        merged[merged_n].lat_us = tstats[ti].deliver_count > 0
            ? tstats[ti].total_latency_us / tstats[ti].deliver_count : 0;
        merged[merged_n].freq = tstats[ti].frequency_hz;
        merged[merged_n].subs = tstats[ti].subscriber_count;
        merged[merged_n].has_lat = 1;
        merged_n++;
    }

    /* 合并远程进程 topics（再扫一次过期，与 bus 聚合同口径） */
    pthread_mutex_lock(&g.remote_stats_mutex);
    remote_stats_prune_locked(clock_now_monotonic_wall_us());
    for (int ri = 0; ri < g.remote_stats_count; ri++) {
        if (!g.remote_stats[ri].valid) continue;
        const StatsPacket* rp = &g.remote_stats[ri].pkt;
        for (uint32_t rti = 0; rti < rp->topic_count && rti < STATS_BRIDGE_MAX_TOPICS; rti++) {
            const RemoteTopicStat* rt = &rp->topics[rti];
            int found = -1;
            for (int mi = 0; mi < merged_n; mi++) {
                if (strcmp(merged[mi].topic, rt->topic) == 0) { found = mi; break; }
            }
            if (found >= 0) {
                merged[found].pub  += rt->publish_count;
                merged[found].del  += rt->deliver_count;
                merged[found].drop += rt->drop_count;
                if (rt->frequency_hz > merged[found].freq) merged[found].freq = rt->frequency_hz;
                if (rt->subscriber_count > merged[found].subs) merged[found].subs = rt->subscriber_count;
            } else if (merged_n < 64) {
                snprintf(merged[merged_n].topic, sizeof(merged[merged_n].topic), "%s", rt->topic);
                merged[merged_n].pub  = rt->publish_count;
                merged[merged_n].del  = rt->deliver_count;
                merged[merged_n].drop = rt->drop_count;
                merged[merged_n].lat_us = rt->p50_latency_us;
                merged[merged_n].freq = rt->frequency_hz;
                merged[merged_n].subs = rt->subscriber_count;
                merged[merged_n].has_lat = 1;
                merged_n++;
            }
        }
    }
    pthread_mutex_unlock(&g.remote_stats_mutex);

    cJSON* topics_arr = cJSON_AddArrayToObject(metrics, "topics");
    for (int mi = 0; mi < merged_n; mi++) {
        cJSON* t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "topic", merged[mi].topic);
        cJSON_AddNumberToObject(t, "pub", (double)merged[mi].pub);
        cJSON_AddNumberToObject(t, "del", (double)merged[mi].del);
        cJSON_AddNumberToObject(t, "drop", (double)merged[mi].drop);
        cJSON_AddNumberToObject(t, "lat_us", (double)merged[mi].lat_us);
        cJSON_AddNumberToObject(t, "freq", merged[mi].freq);
        cJSON_AddNumberToObject(t, "subs", (double)merged[mi].subs);
        cJSON_AddItemToArray(topics_arr, t);
    }

    /* 车辆状态 */
    double spd = json_extract_double(vehicle_state_snap, "spd");
    double tgt = json_extract_double(vehicle_state_snap, "tgt");
    double thr = json_extract_double(vehicle_state_snap, "thr");
    double brk = json_extract_double(vehicle_state_snap, "brk");
    double vx  = json_extract_double(vehicle_state_snap, "x");
    cJSON* vehicle_o = cJSON_AddObjectToObject(metrics, "vehicle");
    cJSON_AddNumberToObject(vehicle_o, "speed", spd);
    cJSON_AddNumberToObject(vehicle_o, "target_speed", tgt);
    cJSON_AddNumberToObject(vehicle_o, "throttle", thr);
    cJSON_AddNumberToObject(vehicle_o, "brake", brk);
    cJSON_AddNumberToObject(vehicle_o, "x", vx);
    cJSON_AddNumberToObject(vehicle_o, "error", tgt - spd);

    /* 3D 场景（从 vehicle/state 提取） */
    double ego_x = json_extract_double(vehicle_state_snap, "x");
    double ego_y = json_extract_double(vehicle_state_snap, "y");
    double ego_z = json_extract_double(vehicle_state_snap, "z");
    double hdg   = json_extract_double(vehicle_state_snap, "hdg");
    double steer = json_extract_double(vehicle_state_snap, "st");

    /* ── samples 环形缓冲：按时间 50ms 降采样（评估器期望 20Hz 时序），
     * 导出频率升到 60Hz 后不随之膨胀——窗口恒为 200×50ms = 10s。 */
    /* lock-step 下采样节拍用仿真时间：样本数由 tick 决定，
     * 不随墙钟抖动（此前 realtime 节流导致 97!=98 类抖动）。 */
    double sample_t = (clock_get_mode() == CLOCK_MODE_LOCK_STEP)
                          ? (double)clock_now_us() / 1000000.0
                          : timestamp;
    /* vehicle/state 未到达前不记样本：ego_* 全是 json_extract 的
     * 缺省 0，记进去就是一帧假的原点位姿。启动竞态下首样本
     * 时有时无这帧零位姿，lock-step full-trajectory 确定性门
     * 实测 sample0 (0,0,0,0) vs (20,1.75,pi,0) 对不齐
     * （2026-12-21 合并波，60=60 样本数对、轨迹首帧错位）。
     * 无数据就不产样本，与弃权显形同口径，不造假帧。 */
    if (vehicle_state_snap[0] != '\0' &&
        (sample_t - g.last_sample_t >= 0.0499 || g.samples_count == 0)) {
        g.last_sample_t = sample_t;
        g.samples[g.samples_head].t = sample_t;
        g.samples[g.samples_head].x = ego_x;
        g.samples[g.samples_head].y = ego_y;
        g.samples[g.samples_head].heading = hdg;
        g.samples[g.samples_head].speed = spd;
        g.samples[g.samples_head].steer = steer;
        g.samples_head = (g.samples_head + 1) % MAX_SAMPLES;
        if (g.samples_count < MAX_SAMPLES) g.samples_count++;
    }

    cJSON* scene = cJSON_AddObjectToObject(metrics, "scene");
    /* schema_version 供前端做兼容性检查，见 docs/FLOWBOARD_SCENE_CONTRACT.md §6 */
    cJSON_AddStringToObject(scene, "schema_version", "1.0.0");
    /* 前端实体渲染数据源：perception → 用 perception_entities（感知输出），
     * 其它/默认 → 用 entities（仿真真值）。与仿真解耦的开关。 */
    cJSON_AddStringToObject(scene, "source",
        g.scene_source[0] ? g.scene_source : "ground_truth");
    /* 仿真时间戳：前端 DeadReckon 数据时间轴（解耦 SSE 交付抖动） */
    if (g.scene_t_us > 0) cJSON_AddNumberToObject(scene, "t_us", g.scene_t_us);
    cJSON* ego_o = cJSON_AddObjectToObject(scene, "ego");
    cJSON_AddNumberToObject(ego_o, "x", ego_x);
    cJSON_AddNumberToObject(ego_o, "y", ego_y);
    if (!isnan(ego_z)) cJSON_AddNumberToObject(ego_o, "z", ego_z);
    cJSON_AddNumberToObject(ego_o, "heading", hdg);
    cJSON_AddNumberToObject(ego_o, "speed", spd);
    cJSON_AddNumberToObject(ego_o, "steer", steer);
    {
        double ego_pitch = json_extract_double(g.latest_vehicle_state, "pitch");
        double ego_roll = json_extract_double(g.latest_vehicle_state, "roll");
        double ego_mu = json_extract_double(g.latest_vehicle_state, "mu_scale");
        if (!isnan(ego_pitch)) cJSON_AddNumberToObject(ego_o, "pitch", ego_pitch);
        if (!isnan(ego_roll))  cJSON_AddNumberToObject(ego_o, "roll", ego_roll);
        if (!isnan(ego_mu) && ego_mu > 0.0) cJSON_AddNumberToObject(ego_o, "mu_scale", ego_mu);
    }

    /* 从 scene/frame 的 ego 实体缓存中补充旧架构缺失字段。
     * vehicle/state 只提供 x/y/hdg/speed/steer 5 个基础字段，
     * 缺少 3D 前端渲染需要的 lights（转向灯/双闪/大灯）、brake（刹车灯）、
     * throttle（油门动画）、vx/vy（速度矢量）、length/width（尺寸）、
     * ai_state（AI 状态标签）、target_vx（巡航速度）。
     *
     * 合并策略：position/heading/speed/steer 以 vehicle/state 为主（物理仿真真值），
     * 其余字段从 scene/frame 补充。scene/frame 与 vehicle/state 来自同一帧，
     * 时间戳一致，不会有 stale data 问题。 */
    if (g.has_scene_frame && g.scene_ego_json[0] != '\0') {
        /* P3 修复：在锁内快照 buffer 到栈副本，锁外 cJSON_Parse。
         * 避免持锁解析（cJSON_Parse ~50μs）阻塞 on_scene_frame 写入。 */
        char ego_snap[sizeof(g.scene_ego_json)];
        size_t ego_snap_len;
        pthread_mutex_lock(&g.scene_frame_mutex);
        ego_snap_len = strlen(g.scene_ego_json);
        if (ego_snap_len >= sizeof(ego_snap)) ego_snap_len = sizeof(ego_snap) - 1;
        memcpy(ego_snap, g.scene_ego_json, ego_snap_len);
        ego_snap[ego_snap_len] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
        cJSON* ego_src = monitor_cJSON_Parse(ego_snap);
        if (ego_src) {
            /* 从 scene/frame ego 补充的字段清单（不在 vehicle/state 中） */
            const char* merge_fields[] = {
                "lights", "brake", "throttle", "vx", "vy",
                "target_vx", "length", "width", "ai_state",
                "lateral_offset",
                "yaw_rate",  /* 前端 heading 外推用（位置/朝向同步，2026-08） */
                "pitch", "roll", "mu_scale", "road_grade", "z",
                NULL
            };
            for (int i = 0; merge_fields[i]; i++) {
                if (cJSON_GetObjectItemCaseSensitive(ego_o, merge_fields[i])) continue;
                cJSON* field = cJSON_GetObjectItem(ego_src, merge_fields[i]);
                if (field) {
                    cJSON* dup = cJSON_Duplicate(field, 1);
                    if (dup) cJSON_AddItemToObject(ego_o, merge_fields[i], dup);
                }
            }
            cJSON_Delete(ego_src);
        }
    }

    cJSON* lane_o = cJSON_AddObjectToObject(scene, "lane");
    cJSON_AddNumberToObject(lane_o, "width", g.lane_width);
    cJSON_AddNumberToObject(lane_o, "count", g.lane_count);
    cJSON_AddNumberToObject(lane_o, "center", 0.0);

    /* Phase 2: 道路弯道几何从 road/geometry topic 获取 */
    if (g.road_curve_length_m > 0.0) {
        cJSON* road_o = cJSON_AddObjectToObject(scene, "road");
        cJSON_AddNumberToObject(road_o, "curve_start_x", g.road_curve_start_x);
        cJSON_AddNumberToObject(road_o, "curve_length_m", g.road_curve_length_m);
        cJSON_AddNumberToObject(road_o, "curve_offset_m", g.road_curve_offset_m);
    }

    /* Phase 3: road_network 从 scene/frame topic 获取（flowsim_node 发布）。
     * 透传 {"edges":[...]} 给 3D 前端，每个 edge 含 nodes[[x,y],...] 供
     * CatmullRomCurve3 构建多段道路。旧场景无 scene/frame 时此字段缺省，
     * 前端 fallback 到 scene.road 的单段弯道几何。 */
    if (g.has_scene_frame && g.scene_road_network_json[0] != '\0') {
        /* P3 修复：锁内快照，锁外解析（同 ego 缓存处理）。 */
        char rn_snap[sizeof(g.scene_road_network_json)];
        size_t rn_snap_len;
        pthread_mutex_lock(&g.scene_frame_mutex);
        rn_snap_len = strlen(g.scene_road_network_json);
        if (rn_snap_len >= sizeof(rn_snap)) rn_snap_len = sizeof(rn_snap) - 1;
        memcpy(rn_snap, g.scene_road_network_json, rn_snap_len);
        rn_snap[rn_snap_len] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
        cJSON* rn = monitor_cJSON_Parse(rn_snap);
        if (rn) {
            cJSON_AddItemToObject(scene, "road_network", rn);
        } else {
            /* Parse 失败诊断：原静默跳过会让前端 3D 道路网消失，无法排查
             * 是 scene 未发布还是 buffer 截断导致 JSON 非法。 */
            static int rn_parse_warn = 0;
            if (rn_parse_warn < 3) {
                LOG_WARN("monitor", "scene_road_network_json cJSON_Parse failed (len=%zu, first 80 chars: %.80s)",
                         rn_snap_len, rn_snap);
                rn_parse_warn++;
            }

        }
    }

    if (g.has_scene_frame) {
        char scenario_name[sizeof(g.scene_scenario_name)];
        pthread_mutex_lock(&g.scene_frame_mutex);
        snprintf(scenario_name, sizeof(scenario_name), "%s", g.scene_scenario_name);
        pthread_mutex_unlock(&g.scene_frame_mutex);
        if (scenario_name[0] != '\0') {
            cJSON_AddStringToObject(scene, "scenario_name", scenario_name);
        }
        pthread_mutex_lock(&g.scene_frame_mutex);
        cJSON_AddStringToObject(scene, "lighting",
                                g.scene_lighting[0] ? g.scene_lighting : "day");
        cJSON_AddStringToObject(scene, "weather",
                                g.scene_weather[0] ? g.scene_weather : "clear");
        cJSON_AddNumberToObject(scene, "visibility_m",
                               g.scene_visibility_m > 0.0 ? g.scene_visibility_m : 1000.0);
        pthread_mutex_unlock(&g.scene_frame_mutex);
    }

    /* traffic_density 自动补给结果（D3-2 可观测性）：flowsim 启动期沿 ego route
     * 自动 spawn NPC 的结论。这是"场景声明了 cars_per_km → 世界里必须真有 NPC"
     * 这条门禁的唯一数据来源（旧实现只有一条 `if (spawned > 0) LOG_INFO`，
     * spawn 数 0 时完全静默）。锁内读 5 个标量、锁外建对象，与上面的
     * lighting/weather 同 pattern。 */
    if (g.has_scene_frame && g.scene_td_enabled) {
        int td_cpk, td_seg, td_sp, td_nr, td_pf;
        pthread_mutex_lock(&g.scene_frame_mutex);
        td_cpk = g.scene_td_cars_per_km;
        td_seg = g.scene_td_route_segs;
        td_sp  = g.scene_td_spawned;
        td_nr  = g.scene_td_npc_route;
        td_pf  = g.scene_td_pool_full;
        pthread_mutex_unlock(&g.scene_frame_mutex);
        cJSON* td = cJSON_AddObjectToObject(scene, "traffic_density");
        cJSON_AddNumberToObject(td, "cars_per_km", (double)td_cpk);
        cJSON_AddNumberToObject(td, "route_segs", (double)td_seg);
        cJSON_AddNumberToObject(td, "spawned", (double)td_sp);
        cJSON_AddNumberToObject(td, "npc_route_spawned", (double)td_nr);
        cJSON_AddBoolToObject(td, "pool_full", td_pf ? 1 : 0);
    }

    /* NPC 行为（方向三）：变道完成次数。始终发（0 可读），供
     * demo_evaluator 的 expect_npc_lane_change 判据区分"没打算变道"与
     * "打算了但一帧中止"。 */
    if (g.has_scene_frame) {
        pthread_mutex_lock(&g.scene_frame_mutex);
        const int npc_lc = g.scene_npc_lc_completed;
        pthread_mutex_unlock(&g.scene_frame_mutex);
        cJSON* npc = cJSON_AddObjectToObject(scene, "npc");
        cJSON_AddNumberToObject(npc, "lane_changes_completed", (double)npc_lc);
    }

    /* 初始化指纹（方向五）：确定性门禁的唯一数据来源。 */
    if (g.has_scene_frame) {
        char fp[32];
        char wlh[32];
        pthread_mutex_lock(&g.scene_frame_mutex);
        snprintf(fp, sizeof(fp), "%s", g.scene_init_fingerprint);
        snprintf(wlh, sizeof(wlh), "%s", g.scene_world_layout_hash);
        pthread_mutex_unlock(&g.scene_frame_mutex);
        if (fp[0]) cJSON_AddStringToObject(scene, "init_fingerprint", fp);
        if (wlh[0]) cJSON_AddStringToObject(scene, "world_layout_hash", wlh);
    }

    /* 施工区（后端单一事实源）：从 scene/frame 缓存透传给前端。
     * 前端 ConstructionView 优先消费 scene.construction_zones 渲染施工区几何，
     * 空时回退到"道路末端 30m"旧逻辑。 */
    if (g.has_scene_frame && g.scene_construction_json[0] != '\0') {
        char cz_snap[sizeof(g.scene_construction_json)];
        size_t cz_snap_len;
        pthread_mutex_lock(&g.scene_frame_mutex);
        cz_snap_len = strlen(g.scene_construction_json);
        if (cz_snap_len >= sizeof(cz_snap)) cz_snap_len = sizeof(cz_snap) - 1;
        memcpy(cz_snap, g.scene_construction_json, cz_snap_len);
        cz_snap[cz_snap_len] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
        cJSON* czs = monitor_cJSON_Parse(cz_snap);
        if (czs) {
            cJSON_AddItemToObject(scene, "construction_zones", czs);
        }
    }

    if (g.has_scene_frame && g.scene_friction_json[0] != '\0') {
        char fz_snap[sizeof(g.scene_friction_json)];
        size_t fz_snap_len;
        pthread_mutex_lock(&g.scene_frame_mutex);
        fz_snap_len = strlen(g.scene_friction_json);
        if (fz_snap_len >= sizeof(fz_snap)) fz_snap_len = sizeof(fz_snap) - 1;
        memcpy(fz_snap, g.scene_friction_json, fz_snap_len);
        fz_snap[fz_snap_len] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
        cJSON* fzs = monitor_cJSON_Parse(fz_snap);
        if (fzs) {
            cJSON_AddItemToObject(scene, "friction_zones", fzs);
        }
    }

    if (g.has_scene_frame && g.scene_parking_goal_json[0] != '\0') {
        char pg_snap[sizeof(g.scene_parking_goal_json)];
        size_t pg_snap_len;
        pthread_mutex_lock(&g.scene_frame_mutex);
        pg_snap_len = strlen(g.scene_parking_goal_json);
        if (pg_snap_len >= sizeof(pg_snap)) pg_snap_len = sizeof(pg_snap) - 1;
        memcpy(pg_snap, g.scene_parking_goal_json, pg_snap_len);
        pg_snap[pg_snap_len] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
        cJSON* pg = monitor_cJSON_Parse(pg_snap);
        if (pg) {
            cJSON_AddItemToObject(scene, "parking_goal", pg);
        }
    }

    if (g.has_scene_frame && g.scene_park_out_json[0] != '\0') {
        char po_snap[sizeof(g.scene_park_out_json)];
        size_t po_snap_len;
        pthread_mutex_lock(&g.scene_frame_mutex);
        po_snap_len = strlen(g.scene_park_out_json);
        if (po_snap_len >= sizeof(po_snap)) po_snap_len = sizeof(po_snap) - 1;
        memcpy(po_snap, g.scene_park_out_json, po_snap_len);
        po_snap[po_snap_len] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
        cJSON* po = monitor_cJSON_Parse(po_snap);
        if (po) {
            cJSON_AddItemToObject(scene, "park_out", po);
        }
    }

    if (g.has_scene_frame && g.scene_parking_slots_json[0] != '\0') {
        char ps_snap[sizeof(g.scene_parking_slots_json)];
        size_t ps_snap_len;
        pthread_mutex_lock(&g.scene_frame_mutex);
        ps_snap_len = strlen(g.scene_parking_slots_json);
        if (ps_snap_len >= sizeof(ps_snap)) ps_snap_len = sizeof(ps_snap) - 1;
        memcpy(ps_snap, g.scene_parking_slots_json, ps_snap_len);
        ps_snap[ps_snap_len] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
        cJSON* ps = monitor_cJSON_Parse(ps_snap);
        if (ps) {
            cJSON_AddItemToObject(scene, "parking_slots", ps);
        }
    }

    if (g.has_scene_frame && g.scene_facilities_json[0] != '\0') {
        char fac_snap[sizeof(g.scene_facilities_json)];
        size_t fac_snap_len;
        pthread_mutex_lock(&g.scene_frame_mutex);
        fac_snap_len = strlen(g.scene_facilities_json);
        if (fac_snap_len >= sizeof(fac_snap)) fac_snap_len = sizeof(fac_snap) - 1;
        memcpy(fac_snap, g.scene_facilities_json, fac_snap_len);
        fac_snap[fac_snap_len] = '\0';
        pthread_mutex_unlock(&g.scene_frame_mutex);
        cJSON* facs = monitor_cJSON_Parse(fac_snap);
        if (facs) {
            cJSON_AddItemToObject(scene, "facilities", facs);
        }
    }

    /* NOA Phase 2.2: 完整 entities 从 scene/frame 透传。
     * 含全部 NPC（最多 24）+ ego + 红绿灯 + ETC 门架 + 停止线。前端 vis/main.js
     * 优先消费 scn.entities 渲染障碍物池（扩到 24），scn.obstacles 作为旧场景
     * fallback。 */
    if (g.has_scene_frame && g.scene_entities_json[0] != '\0') {
        /* P3 修复：锁内快照到堆缓冲（64KB 过大不入栈），锁外 cJSON_Parse。
         * 半新半旧 JSON 是 evaluator 误报 npc teleport 的根因：cJSON 按顺序
         * 解析 entity 数组，若 memcpy 正在覆写中间某个 entity 的 x 坐标，
         * cJSON 会读到旧 y + 新 x（或反之）→ 单帧位移数十~数百米。 */
        size_t ent_snap_len;
        pthread_mutex_lock(&g.scene_frame_mutex);
        ent_snap_len = strlen(g.scene_entities_json);
        char* ent_snap = (char*)malloc(ent_snap_len + 1);
        if (ent_snap) {
            memcpy(ent_snap, g.scene_entities_json, ent_snap_len);
            ent_snap[ent_snap_len] = '\0';
        }
        pthread_mutex_unlock(&g.scene_frame_mutex);
        cJSON* ents = ent_snap ? monitor_cJSON_Parse(ent_snap) : NULL;
        if (ents) {
            cJSON_AddItemToObject(scene, "entities", ents);
        } else {
            /* Parse 失败诊断：原静默跳过会让前端 24-NPC 场景下 NPC 全部消失，
             * 仅剩 ego。前端无任何告警，运维难以定位是 scene 未发布还是 buffer 截断。 */
            static int ent_parse_warn = 0;
            if (ent_parse_warn < 3) {
                LOG_WARN("monitor", "scene_entities_json cJSON_Parse failed (len=%zu, first 80 chars: %.80s)",
                         ent_snap_len, ent_snap ? ent_snap : "(null)");
                ent_parse_warn++;
            }
        }
        free(ent_snap);
    }

    /* 感知实体（perception/tracked_objects，车体系 → 世界 ENU 逆变换）。
     * 可视化与仿真解耦：tracked_objects 的 KF 状态世界系 (wx,wy)，object_tracker
     * 输出时用 vehicle/state ego pose 转为车体系 (bx,by)；这里用同一份 ego pose
     * 逆变换回世界系，前端可据此渲染「感知出来的障碍物」而非仿真真值。
     * 逆变换矩阵（体→世界，与 tracker 的 world→body 恰好互逆）：
     *   wx = ego_x + bx*cos(h) − by*sin(h)
     *   wy = ego_y + bx*sin(h) + by*cos(h)
     * heading 由世界速度矢量推导（tracker 输出 heading 恒 0，无朝向信息）。 */
    if (g.has_tracked_objects) {
        char tracked_snap[sizeof(g.latest_tracked_objects)];
        size_t tk_len;
        pthread_mutex_lock(&g.tracked_mutex);
        tk_len = strlen(g.latest_tracked_objects);
        if (tk_len >= sizeof(tracked_snap)) tk_len = sizeof(tracked_snap) - 1;
        memcpy(tracked_snap, g.latest_tracked_objects, tk_len);
        tracked_snap[tk_len] = '\0';
        pthread_mutex_unlock(&g.tracked_mutex);
        cJSON* tracked = (tk_len > 2) ? monitor_cJSON_Parse(tracked_snap) : NULL;
        if (tracked) {
            cJSON* arr = cJSON_GetObjectItemCaseSensitive(tracked, "objects");
            int n = (arr && cJSON_IsArray(arr)) ? cJSON_GetArraySize(arr) : 0;
            double eh = hdg, cx = ego_x, cy = ego_y;
            double ch_ = cos(eh), sh_ = sin(eh);
            cJSON* pe_arr = cJSON_AddArrayToObject(scene, "perception_entities");
            for (int i = 0; i < n; i++) {
                cJSON* o = cJSON_GetArrayItem(arr, i);
                if (!o) continue;
                cJSON* jx = cJSON_GetObjectItemCaseSensitive(o, "x");
                cJSON* jy = cJSON_GetObjectItemCaseSensitive(o, "y");
                cJSON* jvx = cJSON_GetObjectItemCaseSensitive(o, "vx");
                cJSON* jvy = cJSON_GetObjectItemCaseSensitive(o, "vy");
                if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy)) continue;
                double bx = jx->valuedouble, by = jy->valuedouble;
                double bvx = cJSON_IsNumber(jvx) ? jvx->valuedouble : 0.0;
                double bvy = cJSON_IsNumber(jvy) ? jvy->valuedouble : 0.0;
                /* 体→世界（位置 + 速度） */
                double wx = cx + bx * ch_ - by * sh_;
                double wy = cy + bx * sh_ + by * ch_;
                double wvx = bvx * ch_ - bvy * sh_;
                double wvy = bvx * sh_ + bvy * ch_;
                double spd = sqrt(wvx * wvx + wvy * wvy);
                double heading = atan2(wvy, wvx);
                /* 类别：VEHICLE→car、PEDESTRIAN→pedestrian、其余→car */
                cJSON* jt = cJSON_GetObjectItemCaseSensitive(o, "type");
                const char* tstr = (cJSON_IsString(jt)) ? jt->valuestring : "VEHICLE";
                const char* fe_type = "car";
                if (strncmp(tstr, "PEDESTRIAN", 10) == 0) fe_type = "pedestrian";
                cJSON* pe = cJSON_CreateObject();
                cJSON_AddNumberToObject(pe, "id", cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(o, "id"))
                                          ? cJSON_GetObjectItemCaseSensitive(o, "id")->valuedouble : i);
                cJSON_AddStringToObject(pe, "type", fe_type);
                cJSON_AddNumberToObject(pe, "x", wx);
                cJSON_AddNumberToObject(pe, "y", wy);
                cJSON_AddNumberToObject(pe, "z", 0.0);
                cJSON_AddNumberToObject(pe, "heading", heading);
                cJSON_AddNumberToObject(pe, "speed", spd);
                cJSON_AddNumberToObject(pe, "vx", wvx);
                cJSON_AddNumberToObject(pe, "vy", wvy);
                cJSON_AddNumberToObject(pe, "length", cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(o, "length"))
                                          ? cJSON_GetObjectItemCaseSensitive(o, "length")->valuedouble : 4.6);
                cJSON_AddNumberToObject(pe, "width", cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(o, "width"))
                                          ? cJSON_GetObjectItemCaseSensitive(o, "width")->valuedouble : 2.0);
                cJSON_AddItemToArray(pe_arr, pe);
            }
            cJSON_Delete(tracked);
        }
    }

    /* 感知障碍（perception/obstacles，车体系 → 世界 ENU）。
     * 与上面三路的区别：
     *   scene.entities           = flowsim 真值实体（含基础设施）
     *   scene.obstacles          = vehicle/state 真值障碍（物理安全校验/覆盖率分母）
     *   scene.perception_entities= object_tracker 的**已确认航迹**（可视化用）
     *   scene.perceived          = **perception_node 的原始输出**（CI 识别率用）
     * 识别率必须看感知原始输出：tracked_objects 还叠加了 KF 确认门限与静态/动态
     * 分类，用它会把"跟踪器行为"记到"感知"头上。 */
    if (g.has_perceived) {
        ObstacleList perceived_snap;
        pthread_mutex_lock(&g.perceived_mutex);
        perceived_snap = g.latest_perceived;
        pthread_mutex_unlock(&g.perceived_mutex);
        if (perceived_snap.count > 128) perceived_snap.count = 128;
        /* 时刻对齐：优先用与障碍物时间戳同时刻的 ego 位姿（消掉一个感知周期的滞后），
         * 历史缺失/过期则退回当前位姿并把次数记进诊断计数。 */
        double ego_z_now = json_extract_double(g.latest_vehicle_state, "z");
        double pe_x = ego_x, pe_y = ego_y, pe_z = isnan(ego_z_now) ? 0.0 : ego_z_now, pe_h = hdg;
        if (!ego_pose_at(perceived_snap.timestamp_us, &pe_x, &pe_y, &pe_z, &pe_h)) {
            g.perceived_pose_fallback++;
        }
        double chp = cos(pe_h), shp = sin(pe_h);
        cJSON* pv_arr = cJSON_AddArrayToObject(scene, "perceived");
        for (uint32_t i = 0; i < perceived_snap.count; i++) {
            const Obstacle* ob = &perceived_snap.obstacles[i];
            /* 车体系 (x 前 / y 左) → 世界 ENU（与 perception_entities 同一套逆变换） */
            double wx = pe_x + (double)ob->x * chp - (double)ob->y * shp;
            double wy = pe_y + (double)ob->x * shp + (double)ob->y * chp;
            const char* tname = "car";
            switch (ob->type) {
                case OBJ_TYPE_PEDESTRIAN:   tname = "pedestrian";   break;
                case OBJ_TYPE_CYCLIST:      tname = "cyclist";      break;
                case OBJ_TYPE_CONSTRUCTION: tname = "construction"; break;
                case OBJ_TYPE_SIGN:         tname = "sign";         break;
                case OBJ_TYPE_UNKNOWN:      tname = "unknown";      break;
                default: break;
            }
            cJSON* pv = cJSON_CreateObject();
            cJSON_AddNumberToObject(pv, "id", (double)ob->id);
            cJSON_AddStringToObject(pv, "type", tname);
            cJSON_AddNumberToObject(pv, "x", wx);
            cJSON_AddNumberToObject(pv, "y", wy);
            cJSON_AddNumberToObject(pv, "z", pe_z + (double)ob->z);
            cJSON_AddNumberToObject(pv, "heading", (double)ob->heading + pe_h);
            cJSON_AddNumberToObject(pv, "length", (double)ob->length);
            cJSON_AddNumberToObject(pv, "width", (double)ob->width);
            if (ob->height > 0.05f) {
                cJSON_AddNumberToObject(pv, "height", (double)ob->height);
            }
            cJSON_AddNumberToObject(pv, "confidence", (double)ob->confidence);
            cJSON_AddItemToArray(pv_arr, pv);
        }
        /* 诊断：位姿历史未命中（时间戳差值 >500ms 或无历史）的次数。持续增长说明
         * perception 的时间戳与 monitor 的 ego 位姿历史不同源，识别率会再次被
         * 滞后压低（见 ego_pose_at 的注释）。 */
        cJSON_AddNumberToObject(scene, "perceived_pose_fallback",
                                (double)g.perceived_pose_fallback);
    }

    /* 规划轨迹 path 数组透传给 3D 前端。
     * path 是 Frenet 坐标 [[s,d,spd],...]，前端可沿 road_network 曲线做
     * Frenet→World 转换（有 edge_id 时精确定位，否则搜索最近 edge）。
     * trajectory_edge_id 来自 vehicle/state 的 ego.road_id，指示轨迹所属道路段。 */
    if (g.has_planning && g.trajectory_path_json[0] != '\0') {
        cJSON* path = monitor_cJSON_Parse(g.trajectory_path_json);
        if (path) {
            cJSON_AddItemToObject(scene, "trajectory_path", path);
        }
        cJSON_AddNumberToObject(scene, "trajectory_edge_id", (double)g.ego_road_id);
    }

    /* M2: 多模态运动预测透传至 metrics.scene.predictions (供 3D 前端流光带渲染) */
    if (g.has_prediction_tracks && g.prediction_tracks_json[0] != '\0') {
        static char pred_snap[sizeof(g.prediction_tracks_json)];
        size_t pred_len;
        pthread_mutex_lock(&g.prediction_mutex);
        pred_len = strlen(g.prediction_tracks_json);
        if (pred_len >= sizeof(pred_snap)) pred_len = sizeof(pred_snap) - 1;
        memcpy(pred_snap, g.prediction_tracks_json, pred_len);
        pred_snap[pred_len] = '\0';
        pthread_mutex_unlock(&g.prediction_mutex);
        cJSON* pred = (pred_len > 2) ? monitor_cJSON_Parse(pred_snap) : NULL;
        if (pred) {
            cJSON* tracks = cJSON_GetObjectItemCaseSensitive(pred, "tracks");
            if (tracks) {
                cJSON* dup = cJSON_Duplicate(tracks, 1);
                if (dup) cJSON_AddItemToObject(scene, "predictions", dup);
            } else {
                cJSON_AddItemToObject(scene, "predictions", pred);
                pred = NULL;
            }
            if (pred) cJSON_Delete(pred);
        }
    }

    /* 障碍物（从 vehicle/state 动态读取） */
    int n_obs = json_extract_int(vehicle_state_snap, "n_obs");
    if (n_obs < 0) n_obs = 0;
    if (n_obs > 128) n_obs = 128;

#define MAX_OBS_SCENE 128
#define OBS_FALLBACK_CAR_LEN   4.6
#define OBS_FALLBACK_CAR_WID   2.0
#define OBS_FALLBACK_PED_SIZE  0.6
    double ox[MAX_OBS_SCENE], oy[MAX_OBS_SCENE], ovx[MAX_OBS_SCENE], ovy[MAX_OBS_SCENE];
    double olen[MAX_OBS_SCENE], owid[MAX_OBS_SCENE];
    double oz[MAX_OBS_SCENE], ohgt[MAX_OBS_SCENE], ohdg[MAX_OBS_SCENE];
    int    oid[MAX_OBS_SCENE];
    char   otype[MAX_OBS_SCENE][24];
    char kn[20];
    for (int i = 0; i < n_obs; i++) {
        snprintf(kn, sizeof(kn), "oid%d", i);
        oid[i] = json_extract_int(vehicle_state_snap, kn);
        snprintf(kn, sizeof(kn), "ox%d", i);
        ox[i] = json_extract_double(vehicle_state_snap, kn);
        snprintf(kn, sizeof(kn), "oy%d", i);
        oy[i] = json_extract_double(vehicle_state_snap, kn);
        snprintf(kn, sizeof(kn), "ov%d", i);
        ovx[i] = json_extract_double(vehicle_state_snap, kn);
        snprintf(kn, sizeof(kn), "ovy%d", i);
        ovy[i] = json_extract_double(vehicle_state_snap, kn);
        snprintf(kn, sizeof(kn), "ot%d", i);
        json_extract_string(vehicle_state_snap, kn, otype[i], sizeof(otype[i]));
        if (otype[i][0] == '\0') {
            snprintf(otype[i], sizeof(otype[i]), "car");
        }
        int is_ped = strcmp(otype[i], "pedestrian") == 0;
        snprintf(kn, sizeof(kn), "ol%d", i);
        olen[i] = json_extract_double(vehicle_state_snap, kn);
        if (olen[i] < 0.1) olen[i] = is_ped ? OBS_FALLBACK_PED_SIZE : OBS_FALLBACK_CAR_LEN;
        snprintf(kn, sizeof(kn), "ow%d", i);
        owid[i] = json_extract_double(vehicle_state_snap, kn);
        if (owid[i] < 0.1) owid[i] = is_ped ? OBS_FALLBACK_PED_SIZE : OBS_FALLBACK_CAR_WID;
        snprintf(kn, sizeof(kn), "oz%d", i);
        oz[i] = json_extract_double(vehicle_state_snap, kn);
        snprintf(kn, sizeof(kn), "oh%d", i);
        ohgt[i] = json_extract_double(vehicle_state_snap, kn);
        if (ohgt[i] < 0.05) ohgt[i] = is_ped ? 1.75 : 1.5;
        snprintf(kn, sizeof(kn), "ohdg%d", i);
        ohdg[i] = json_extract_double(vehicle_state_snap, kn);
    }
    cJSON* obs_arr = cJSON_AddArrayToObject(scene, "obstacles");
    for (int i = 0; i < n_obs; i++) {
        double rx = ox[i] - ego_x;
        double ry = oy[i] - ego_y;
        cJSON* ob = cJSON_CreateObject();
        cJSON_AddNumberToObject(ob, "id", oid[i] > 0 ? oid[i] : i);
        cJSON_AddStringToObject(ob, "type", otype[i]);
        cJSON_AddNumberToObject(ob, "x", rx);
        cJSON_AddNumberToObject(ob, "y", ry);
        cJSON_AddNumberToObject(ob, "z", oz[i]);
        cJSON_AddNumberToObject(ob, "vx", ovx[i]);
        cJSON_AddNumberToObject(ob, "vy", ovy[i]);
        cJSON_AddNumberToObject(ob, "len", olen[i]);
        cJSON_AddNumberToObject(ob, "wid", owid[i]);
        cJSON_AddNumberToObject(ob, "height", ohgt[i]);
        cJSON_AddNumberToObject(ob, "heading", ohdg[i]);
        cJSON_AddItemToArray(obs_arr, ob);
    }

    /* LiDAR 点云（对每个障碍物生成环形点，加地面环带） */
    cJSON* lidar_arr = cJSON_AddArrayToObject(scene, "lidar");
    for (int oi = 0; oi < n_obs; oi++) {
        double rx = ox[oi] - ego_x;
        double ry = oy[oi] - ego_y;
        if (rx < -20 || rx > 60) continue;
        for (int k = 0; k < 6; k++) {
            double a = (double)k / 6.0 * (2.0 * M_PI);
            cJSON* pt = cJSON_CreateArray();
            cJSON_AddItemToArray(pt, cJSON_CreateNumber(rx + cos(a) * 1.0));
            cJSON_AddItemToArray(pt, cJSON_CreateNumber(ry + sin(a) * 2.3));
            cJSON_AddItemToArray(pt, cJSON_CreateNumber(0.4));
            cJSON_AddItemToArray(lidar_arr, pt);
        }
    }
    for (int k = 0; k < 12; k++) {
        double a = (double)k / 12.0 * (2.0 * M_PI);
        cJSON* pt = cJSON_CreateArray();
        cJSON_AddItemToArray(pt, cJSON_CreateNumber(cos(a) * (10.0 + (k % 3) * 4.0)));
        cJSON_AddItemToArray(pt, cJSON_CreateNumber(sin(a) * (10.0 + (k % 3) * 4.0)));
        cJSON_AddItemToArray(pt, cJSON_CreateNumber(0.0));
        cJSON_AddItemToArray(lidar_arr, pt);
    }

    /* Registry */
    if (g.registry_json_cache) {
        cJSON* reg = monitor_cJSON_Parse(g.registry_json_cache);
        if (reg) {
            cJSON_AddItemToObject(metrics, "registry", reg);
        }
    }

    /* Sysmon */
    cJSON* sysmon_o = cJSON_AddObjectToObject(metrics, "sysmon");
    cJSON_AddNumberToObject(sysmon_o, "cpu_total_pct", g.sysmon_cache.cpu_total_pct);
    cJSON_AddNumberToObject(sysmon_o, "cpu_user_pct", g.sysmon_cache.cpu_user_pct);
    cJSON_AddNumberToObject(sysmon_o, "cpu_sys_pct", g.sysmon_cache.cpu_sys_pct);
    cJSON_AddNumberToObject(sysmon_o, "cpu_iowait_pct", g.sysmon_cache.cpu_iowait_pct);
    cJSON_AddNumberToObject(sysmon_o, "cpu_idle_pct", g.sysmon_cache.cpu_idle_pct);
    cJSON_AddNumberToObject(sysmon_o, "cpu_count", g.sysmon_cache.cpu_count);
    cJSON_AddNumberToObject(sysmon_o, "mem_total_kb", (double)g.sysmon_cache.mem_total_kb);
    cJSON_AddNumberToObject(sysmon_o, "mem_used_kb", (double)g.sysmon_cache.mem_used_kb);
    cJSON_AddNumberToObject(sysmon_o, "mem_used_pct", g.sysmon_cache.mem_used_pct);
    cJSON_AddNumberToObject(sysmon_o, "mem_available_kb", (double)g.sysmon_cache.mem_available_kb);
    cJSON_AddNumberToObject(sysmon_o, "proc_rss_kb", (double)g.sysmon_cache.proc_rss_kb);
    cJSON_AddNumberToObject(sysmon_o, "proc_vms_kb", (double)g.sysmon_cache.proc_vms_kb);
    cJSON_AddNumberToObject(sysmon_o, "disk_read_bps", g.sysmon_cache.disk_read_bps);
    cJSON_AddNumberToObject(sysmon_o, "disk_write_bps", g.sysmon_cache.disk_write_bps);
    cJSON_AddNumberToObject(sysmon_o, "load1", g.sysmon_cache.load1);
    cJSON_AddNumberToObject(sysmon_o, "load5", g.sysmon_cache.load5);
    cJSON_AddNumberToObject(sysmon_o, "load15", g.sysmon_cache.load15);
    cJSON_AddNumberToObject(sysmon_o, "uptime_sec", g.sysmon_cache.uptime_sec);
    cJSON_AddNumberToObject(sysmon_o, "thread_count", g.sysmon_cache.thread_count);

    cJSON* threads_arr = cJSON_AddArrayToObject(sysmon_o, "threads");
    for (int ti = 0; ti < g.sysmon_cache.thread_count && ti < 64; ti++) {
        SysMonitorThreadSnapshot* th = &g.sysmon_cache.threads[ti];
        cJSON* thr = cJSON_CreateObject();
        cJSON_AddNumberToObject(thr, "tid", (double)(int)th->tid);
        cJSON_AddStringToObject(thr, "name", th->name);
        cJSON_AddNumberToObject(thr, "cpu_pct", th->cpu_pct);
        char state_str[2] = { th->state, '\0' };
        cJSON_AddStringToObject(thr, "state", state_str);
        cJSON_AddItemToArray(threads_arr, thr);
    }

    /* 进程级列表（系统负载 + 各进程 CPU/RSS + 每进程线程） */
    cJSON* procs_arr = cJSON_AddArrayToObject(sysmon_o, "procs");
    for (int pi = 0; pi < pproc_count; pi++) {
        SysMonitorProcSnapshot* ps = &psnaps[pi];
        cJSON* pj = cJSON_CreateObject();
        cJSON_AddNumberToObject(pj, "pid", (double)(int)ps->pid);
        cJSON_AddStringToObject(pj, "name", ps->name);
        cJSON_AddNumberToObject(pj, "cpu_pct", ps->cpu_pct);
        cJSON_AddNumberToObject(pj, "rss_kb", (double)ps->rss_kb);
        cJSON_AddNumberToObject(pj, "thread_count", ps->thread_count);
        cJSON* pth = cJSON_AddArrayToObject(pj, "threads");
        for (int ti = 0; ti < ps->thread_count && ti < SYSMON_PROC_THREADS; ti++) {
            SysMonitorThreadSnapshot* th2 = &ps->threads[ti];
            cJSON* thr = cJSON_CreateObject();
            cJSON_AddNumberToObject(thr, "tid", (double)(int)th2->tid);
            cJSON_AddStringToObject(thr, "name", th2->name);
            cJSON_AddNumberToObject(thr, "cpu_pct", th2->cpu_pct);
            char st2[2] = { th2->state, '\0' };
            cJSON_AddStringToObject(thr, "state", st2);
            cJSON_AddItemToArray(pth, thr);
        }
        cJSON_AddItemToArray(procs_arr, pj);
    }
    /* psnaps 为文件级缓存（1Hz 节流复用），monitor_cleanup 释放 */

    /* ── samples 数组（环形缓冲 -> JSON，供 evaluator 时序分析） ── */
    cJSON* samples_arr = cJSON_AddArrayToObject(root, "samples");
    int start_idx = (g.samples_count < MAX_SAMPLES) ? 0
                    : g.samples_head;  /* samples_head 指向最旧的有效帧 */
    for (int i = 0; i < g.samples_count; i++) {
        int idx = (start_idx + i) % MAX_SAMPLES;
        if (g.samples[idx].t == 0.0) continue;  /* 跳过未初始化帧 */
        cJSON* s_obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(s_obj, "t", g.samples[idx].t);
        cJSON_AddNumberToObject(s_obj, "x", g.samples[idx].x);
        cJSON_AddNumberToObject(s_obj, "y", g.samples[idx].y);
        cJSON_AddNumberToObject(s_obj, "heading", g.samples[idx].heading);
        cJSON_AddNumberToObject(s_obj, "speed", g.samples[idx].speed);
        cJSON_AddNumberToObject(s_obj, "steer", g.samples[idx].steer);
        cJSON_AddItemToArray(samples_arr, s_obj);
    }

    /* ── Serialize to compact JSON string ──
     * cJSON_PrintUnformatted 比 cJSON_Print 小 30-40%（无缩进/换行），
     * SSE 端 sse_flatten_payload 本就会删掉这些空白，两边都省 CPU。
     * 同时 json_str 直接用于 IPC 发布，不再从磁盘读回——消除每帧一次
     * 冗余的 fopen/fread/fclose。 */
    char* json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    /* 写入 state_file（foxglove_bridge.py / 文件桥接回退消费）。
     * 缓冲区需容纳 state_file[512] + ".tmp" 后缀 + '\0'，故取 520。 */
    char tmp_path[520];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g.state_file);
    FILE* jf = fopen(tmp_path, "w");
    if (jf) {
        fprintf(jf, "%s", json_str);
        fclose(jf);
#if defined(_WIN32)
        /* POSIX rename() replaces an existing destination atomically, but the
         * MSVCRT variant does not.  Without MOVEFILE_REPLACE_EXISTING the first
         * snapshot remains forever and FlowBoard/file fallback shows stale 3D. */
        if (!MoveFileExA(tmp_path, g.state_file,
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            LOG_WARN("monitor", "state file replace failed (%lu)",
                     (unsigned long)GetLastError());
            remove(tmp_path);
        }
#else
        rename(tmp_path, g.state_file);
#endif
    }

    /* Publish via IPC dashboard bridge for flowmond.
     * 浏览器只消费实时 metrics，不读取顶层 samples 历史；samples 仅供直接读取
     * state_file 的 evaluator/trace 工具使用。完整 JSON 约 72KB，会跨过 IPC
     * 65KB 分块阈值而每帧复制两个固定 chunk（约 130KB）。samples 是根对象最后
     * 一个字段，生成轻量副本裁掉它后约 42KB，保持单 chunk，文件契约不变。 */
    if (g.dashboard_ch) {
        size_t bridge_len = strlen(json_str);
        char* samples_field = find_last_substring(json_str, ",\"samples\":[");
        if (samples_field && bridge_len > 0 && json_str[bridge_len - 1] == '}') {
            *samples_field = '}';
            samples_field[1] = '\0';
            bridge_len = (size_t)(samples_field - json_str) + 1;
        }
        if (dashboard_bridge_publish(g.dashboard_ch, json_str, bridge_len) != 0) {
            LOG_WARN("monitor", "dashboard bridge publish failed, will reopen channel");
            ipc_channel_close(g.dashboard_ch);
            g.dashboard_ch = NULL;
            g.dashboard_retry_after_us = clock_now_us() + 1000000ULL;
        }
    }
    cJSON_free(json_str);
}

/* ── 任务主循环（托管模式 execute） ──────────────────────────── */

static int monitor_execute(TaskBase* task) {
    fp_env_init();  /* FTZ/DAZ：线程入口兜底，防 denormal 进 JSON 触发 glibc strtod 断言（CI integration smoke 必现） */
    pthread_setname_np(pthread_self(), "monitor");
    long period_us = (long)(1.0 / g.frequency_hz * 1e6);
    /* 绝对节拍调度：deadline += period，睡"剩余时间"而非固定 period。
     * 旧的 usleep(period)+work 模式会把工作耗时（JSON 构建 / proc 扫描等
     * 数 ms）累加进周期：20Hz 配置实跑 ~18Hz(56ms)，与 scene 20Hz(50ms)
     * 拍频混叠，导出流每 ~0.5s 出现一次双步跳变，被前端死推算放大为
     * 可见顿挫。绝对节拍保证导出周期恒 = period，不受工作耗时影响。 */
    uint64_t next_deadline_us = clock_now_us() + (uint64_t)period_us;
    /* stats bridge subscriber 重试计数器：多进程启动顺序不定，若 monitor
     * 先于其它节点 publisher 启动，subscriber_open 返回 NULL。在主循环里
     * 重试，直到连上其它进程创建的共享内存通道（限 120 周期，2Hz≈60s）。 */
    int stats_sub_retry = 0;

    /* RateControl: 通过 scheduler 注册的 rate_control 做频率门控，
     * 避免 usleep 抖动导致实际频率超过配置值。 */
    /* RateControl/LatencyTracker not yet implemented — use simple usleep */

    while (!task->should_stop) {
        if (!clock_lockstep_sync(&g_lockstep, 100)) {
            LOG_ERROR("monitor",
                      "lock-step sync failed — explicit stop, not "
                      "running unsynchronized");
            break;
        }
        if (!g.embedded_mode) monitor_try_reopen_ipc_bridges();

        if (clock_get_mode() == CLOCK_MODE_LOCK_STEP) {
            /* lock-step 由屏障 sync 节拍；deadline 是仿真时间，
             * 拿它 usleep 墙钟会在 tick 预算冻结时睡出无界时长，
             * stop 时楔死 join（实测 hook-watchdog 124）。 */
            next_deadline_us = clock_now_us() + (uint64_t)period_us;
        } else {
            uint64_t sleep_now_us = clock_now_us();
            if (sleep_now_us < next_deadline_us)
                usleep((unsigned long)(next_deadline_us - sleep_now_us));
            next_deadline_us += (uint64_t)period_us;
            /* 落后超过一个整周期（调试暂停/瞬时过载）则重置节拍，避免追赶风暴 */
            sleep_now_us = clock_now_us();
            if (sleep_now_us > next_deadline_us + (uint64_t)period_us)
                next_deadline_us = sleep_now_us + (uint64_t)period_us;
        }
        if (task->should_stop) break;

        /* RateControl 门控：若距上次执行不足 period_us，跳过本次 */

        uint64_t t0 = clock_now_us();

        if (g.embedded_mode) {
            uint64_t now_us = clock_now_us();
            uint64_t realtime_us = clock_now_realtime_us();
            SysMonitorSnapshot snapshot;
            if (g.sysmon && sysmonitor_snapshot(g.sysmon, &snapshot) == 0) {
                bool critical = snapshot.cpu_total_pct >= g.pem_cpu_critical_pct ||
                                snapshot.mem_used_pct >= g.pem_mem_critical_pct;
                double values[8] = {
                    snapshot.cpu_total_pct, snapshot.mem_used_pct,
                    (double)snapshot.proc_rss_kb, snapshot.load1,
                    (double)snapshot.thread_count, snapshot.disk_read_bps,
                    snapshot.disk_write_bps, 0.0
                };
                pem_runtime_update_metric(&g.pem_runtime, PEM_RECORD_SYSTEM,
                                          critical ? 1u : 0u, now_us, realtime_us,
                                          "system", values, critical);
            }
            TopicStats topics[64];
            int topic_count = message_bus_get_all_topic_stats(g.bus, topics, 64);
            for (int i = 0; i < topic_count; i++) {
                int state_index = find_or_add_name_slot(
                    g.pem_topic_state[0].topic, sizeof(g.pem_topic_state[0]), 64,
                    topics[i].topic);
                bool critical = state_index >= 0 &&
                    (topics[i].drop_count >
                         g.pem_topic_state[state_index].drop_count ||
                     topics[i].deadline_violations >
                         g.pem_topic_state[state_index].deadline_count);
                double values[8] = {
                    topics[i].frequency_hz,
                    topics[i].deliver_count > 0
                        ? (double)topics[i].total_latency_us /
                          (double)topics[i].deliver_count : 0.0,
                    (double)topics[i].p99_latency_us,
                    (double)topics[i].drop_count,
                    (double)topics[i].subscriber_count,
                    (double)topics[i].publish_count,
                    (double)topics[i].deliver_count,
                    (double)topics[i].deadline_violations
                };
                pem_runtime_update_metric(&g.pem_runtime, PEM_RECORD_TOPIC,
                                          critical ? 1u : 0u, now_us, realtime_us,
                                          topics[i].topic, values, critical);
                if (state_index >= 0) {
                    g.pem_topic_state[state_index].drop_count = topics[i].drop_count;
                    g.pem_topic_state[state_index].deadline_count =
                        topics[i].deadline_violations;
                }
            }
            HealthSnapshot health[HEALTH_MAX_NODES];
            int health_count = health_get_all(health, HEALTH_MAX_NODES);
            for (int i = 0; i < health_count; i++) {
                int state_index = find_or_add_name_slot(
                    g.pem_health_state[0].name, sizeof(g.pem_health_state[0]),
                    HEALTH_MAX_NODES, health[i].name);
                bool changed = state_index >= 0 &&
                    health[i].status != g.pem_health_state[state_index].status;
                double values[8] = {
                    (double)health[i].status, (double)health[i].caps,
                    (double)health[i].error_count, (double)health[i].avg_latency_us,
                    (double)health[i].p99_latency_us, (double)health[i].stall_count,
                    health[i].cpu_pct, (double)health[i].last_heartbeat_us
                };
                pem_runtime_update_metric(&g.pem_runtime, PEM_RECORD_HEALTH,
                                          changed ? 1u : 0u, now_us, realtime_us,
                                          health[i].name, values,
                                          changed && health[i].status != HEALTH_OK);
                if (state_index >= 0)
                    g.pem_health_state[state_index].status = health[i].status;
            }
            /* 判死权威 tick：本分支与主循环分支互斥（本分支 continue），
             * 每周期恰好 tick 一次，不是双 tick。契约见 degrade_ladder.h。 */
            degrade_supervisor_tick((int64_t)(clock_now_monotonic_wall_us() / 1000));
            DegradeState degrade_snap;
            degrade_snapshot(&degrade_snap);  /* 跃迁判定与证据同代自洽 */
            DegradeState* degrade = &degrade_snap;
            if (degrade->degrade_level != g.pem_last_degrade_level ||
                degrade->degrade_reason != g.pem_last_degrade_reason) {
                double values[8] = {
                    (double)degrade->degrade_level, (double)degrade->degrade_reason,
                    (double)degrade->degrade_timestamp_ms,
                    (double)degrade->l1_disable_lane_change,
                    degrade->l1_speed_limit, degrade->l1_safety_margin, 0.0, 0.0
                };
                pem_runtime_emit_event(&g.pem_runtime, PEM_RECORD_EVENT, 1u,
                                       now_us, realtime_us, "degrade_transition",
                                       values, degrade->degrade_level > DEGRADE_L0);
                cJSON* event = cJSON_CreateObject();
                if (event) {
                    cJSON_AddNumberToObject(event, "level", degrade->degrade_level);
                    cJSON_AddNumberToObject(event, "reason", degrade->degrade_reason);
                    cJSON_AddNumberToObject(event, "transition_ms",
                                            (double)degrade->degrade_timestamp_ms);
                    char* event_json = cJSON_PrintUnformatted(event);
                    if (event_json) {
                        transport_publish(g.transport, "pem/degrade_event",
                                          (const uint8_t*)event_json,
                                          (uint32_t)strlen(event_json) + 1);
                        free(event_json);
                    }
                    cJSON_Delete(event);
                }
                g.pem_last_degrade_level = degrade->degrade_level;
                g.pem_last_degrade_reason = degrade->degrade_reason;
            }

            /* ── L3-P2 EDR：L3 法规事件（只在**跃迁**时记一条）─────────────
             * 来源：monitor 已缓存的 tor/state 与 odd/state JSON。
             * 关键事件（critical=true）走 fsync —— L3 取证要求掉电不可丢。
             * 碰撞前后窗口由 PEM 持续记录的周期量提供，此处只记碰撞本身。 */
            {
                cJSON* tor = g.tor_state_json[0]
                    ? monitor_cJSON_Parse(g.tor_state_json) : NULL;
                cJSON* odd = g.odd_state_json[0]
                    ? monitor_cJSON_Parse(g.odd_state_json) : NULL;

                const char* tor_state = NULL;
                int tor_code = -1, mrm_active = -1;
                double tor_countdown = 0.0, tor_speed = 0.0;
                int dms_attention = 0, dms_will = 0;
                double dms_latency = 0.0, mrm_target = 0.0;
                if (tor) {
                    cJSON* j = cJSON_GetObjectItemCaseSensitive(tor, "state");
                    if (cJSON_IsString(j)) {
                        tor_state = j->valuestring;
                        tor_code = l3_edr_tor_state_code(tor_state);
                    }
                    if ((j = cJSON_GetObjectItemCaseSensitive(tor, "countdown_s")) &&
                        cJSON_IsNumber(j)) tor_countdown = j->valuedouble;
                    if ((j = cJSON_GetObjectItemCaseSensitive(tor, "speed")) &&
                        cJSON_IsNumber(j)) tor_speed = j->valuedouble;
                    cJSON* dms = cJSON_GetObjectItemCaseSensitive(tor, "dms");
                    if (cJSON_IsObject(dms)) {
                        cJSON* a = cJSON_GetObjectItemCaseSensitive(dms, "attention");
                        if (cJSON_IsBool(a)) dms_attention = cJSON_IsTrue(a) ? 1 : 0;
                        cJSON* w = cJSON_GetObjectItemCaseSensitive(dms, "will_takeover");
                        if (cJSON_IsBool(w)) dms_will = cJSON_IsTrue(w) ? 1 : 0;
                        cJSON* l = cJSON_GetObjectItemCaseSensitive(dms, "takeover_latency_s");
                        if (cJSON_IsNumber(l)) dms_latency = l->valuedouble;
                    }
                    cJSON* mrm = cJSON_GetObjectItemCaseSensitive(tor, "mrm");
                    if (cJSON_IsObject(mrm)) {
                        cJSON* a = cJSON_GetObjectItemCaseSensitive(mrm, "active");
                        if (cJSON_IsBool(a)) mrm_active = cJSON_IsTrue(a) ? 1 : 0;
                        cJSON* t = cJSON_GetObjectItemCaseSensitive(mrm, "target_speed");
                        if (cJSON_IsNumber(t)) mrm_target = t->valuedouble;
                    }
                }

                int odd_in = -1;
                int odd_violations = 0;
                double odd_visibility = 0.0, odd_loc_age = 0.0, odd_route_age = 0.0;
                double odd_t_s = 0.0;
                if (odd) {
                    cJSON* j = cJSON_GetObjectItemCaseSensitive(odd, "in_odd");
                    if (cJSON_IsBool(j)) odd_in = cJSON_IsTrue(j) ? 1 : 0;
                    cJSON* v = cJSON_GetObjectItemCaseSensitive(odd, "violations");
                    if (cJSON_IsArray(v)) odd_violations = cJSON_GetArraySize(v);
                    if ((j = cJSON_GetObjectItemCaseSensitive(odd, "visibility_m")) &&
                        cJSON_IsNumber(j)) odd_visibility = j->valuedouble;
                    if ((j = cJSON_GetObjectItemCaseSensitive(odd, "loc_age_ms")) &&
                        cJSON_IsNumber(j)) odd_loc_age = j->valuedouble;
                    if ((j = cJSON_GetObjectItemCaseSensitive(odd, "route_age_ms")) &&
                        cJSON_IsNumber(j)) odd_route_age = j->valuedouble;
                    if ((j = cJSON_GetObjectItemCaseSensitive(odd, "t_s")) &&
                        cJSON_IsNumber(j)) odd_t_s = j->valuedouble;
                }

                const double sim_t = odd_t_s;

                /* ① ODD 退出/重入（TOR 的**前提**，必须与 TOR 成对可读）*/
                if (odd_in >= 0 &&
                    ((g.pem_last_odd_in >= 0 && odd_in != g.pem_last_odd_in) ||
                     (g.pem_last_odd_in < 0 && odd_in == 0))) {
                    double vals[8];
                    l3_edr_values_init(vals);
                    vals[0] = odd_in;
                    vals[1] = odd_violations;
                    vals[2] = odd_visibility;
                    vals[3] = odd_loc_age;
                    vals[4] = odd_route_age;
                    vals[5] = (double)degrade->degrade_level;
                    vals[6] = sim_t;
                    pem_runtime_emit_event(&g.pem_runtime, PEM_RECORD_EVENT, 1u,
                                           now_us, realtime_us, L3_EDR_EV_ODD_EXIT,
                                           vals, true /* critical → fsync */);
                }

                /* ② 系统激活/退出 + ③ TOR 请求/接管 + ④ MRM 进入/完成 */
                if (tor_code >= 0 && g.pem_last_tor_code >= 0 &&
                    tor_code != g.pem_last_tor_code) {
                    const int prev = g.pem_last_tor_code;

                    /* 激活/退出：涉及 {OFF, ACTIVE} 的跃迁 */
                    const bool act_edge =
                        (tor_code == L3_EDR_TOR_OFF || tor_code == L3_EDR_TOR_ACTIVE ||
                         prev == L3_EDR_TOR_OFF || prev == L3_EDR_TOR_ACTIVE);
                    if (act_edge) {
                        double vals[8];
                        l3_edr_values_init(vals);
                        vals[0] = (tor_code == L3_EDR_TOR_ACTIVE) ? 1.0 : 0.0;
                        vals[1] = (double)prev;
                        vals[2] = (double)tor_code;
                        vals[3] = sim_t;
                        vals[4] = tor_countdown;
                        pem_runtime_emit_event(&g.pem_runtime, PEM_RECORD_EVENT, 1u,
                                               now_us, realtime_us, L3_EDR_EV_ACTIVATION,
                                               vals, true);
                    }

                    /* TOR：进入/离开 {TOR_REQUESTED, DRIVER_TAKEOVER} */
                    const bool tor_edge =
                        (tor_code == L3_EDR_TOR_REQUESTED ||
                         tor_code == L3_EDR_TOR_DRIVER_TAKEOVER ||
                         prev == L3_EDR_TOR_REQUESTED ||
                         prev == L3_EDR_TOR_DRIVER_TAKEOVER);
                    if (tor_edge) {
                        double vals[8];
                        l3_edr_values_init(vals);
                        vals[0] = (double)tor_code;
                        vals[1] = tor_countdown;
                        vals[2] = (odd_in == 1) ? 1.0 : 0.0;
                        vals[3] = (double)dms_attention;
                        vals[4] = (double)dms_will;
                        vals[5] = dms_latency;
                        vals[6] = sim_t;
                        pem_runtime_emit_event(&g.pem_runtime, PEM_RECORD_EVENT, 1u,
                                               now_us, realtime_us, L3_EDR_EV_TOR,
                                               vals, true);
                    }

                    /* MRM：进入/离开 MRM 状态 */
                    if (tor_code == L3_EDR_TOR_MRM || prev == L3_EDR_TOR_MRM) {
                        double vals[8];
                        l3_edr_values_init(vals);
                        vals[0] = (tor_code == L3_EDR_TOR_MRM) ? 1.0 : 0.0;
                        vals[1] = mrm_target;
                        vals[2] = tor_speed;
                        vals[3] = (double)degrade->degrade_reason;
                        vals[4] = sim_t;
                        pem_runtime_emit_event(&g.pem_runtime, PEM_RECORD_EVENT, 1u,
                                               now_us, realtime_us, L3_EDR_EV_MRM,
                                               vals, true);
                    }
                }

                /* ④ MRM 执行边沿：tor.state 未必跟着变（例如 ACTIVE 下直接 MRM），
                 * 故 mrm.active 单独做一次边沿检测，避免漏记。 */
                if (mrm_active >= 0 && g.pem_last_mrm_active >= 0 &&
                    mrm_active != g.pem_last_mrm_active) {
                    double vals[8];
                    l3_edr_values_init(vals);
                    vals[0] = (double)mrm_active;
                    vals[1] = mrm_target;
                    vals[2] = tor_speed;
                    vals[3] = (double)degrade->degrade_reason;
                    vals[4] = sim_t;
                    pem_runtime_emit_event(&g.pem_runtime, PEM_RECORD_EVENT, 1u,
                                           now_us, realtime_us, L3_EDR_EV_MRM,
                                           vals, true);
                }

                if (odd_in >= 0) g.pem_last_odd_in = odd_in;
                if (tor_code >= 0) g.pem_last_tor_code = tor_code;
                if (mrm_active >= 0) g.pem_last_mrm_active = mrm_active;

                if (tor) cJSON_Delete(tor);
                if (odd) cJSON_Delete(odd);
            }
            if (pem_runtime_drain(&g.pem_runtime, monitor_write_pem_runtime_record,
                                  NULL, PEM_RUNTIME_EVENT_CAPACITY +
                                  PEM_RUNTIME_METRIC_CAPACITY) < 0) {
                LOG_ERROR("monitor", "PEM runtime drain failed");
            }
            continue;
        }

        /* 重试 stats bridge subscriber（每个周期试一次，连上即止） */
        if (!g.stats_sub && stats_sub_retry < 120) {
            stats_sub_retry++;
            g.stats_sub = stats_bridge_subscriber_open(on_remote_stats, NULL);
            if (g.stats_sub) {
                ipc_channel_start(g.stats_sub);
                LOG_INFO("monitor", "stats bridge subscriber opened on retry #%d", stats_sub_retry);
            }
        }

        /* 收集并导出仪表盘 JSON */
        export_dashboard_json();

        /* §11.2: degrade supervisor tick — 检查各节点心跳超时，自动递进降级。
         * 与 PEM 分支的 tick 互斥（那边 continue），每周期恰好一次。 */
        degrade_supervisor_tick((int64_t)(clock_now_monotonic_wall_us() / 1000));

        /* Publish stats via IPC bridge for flowmond */
        if (g.stats_ch) {
            if (stats_bridge_publish(g.stats_ch, g.bus, "monitor_node") != 0) {
                LOG_WARN("monitor", "stats bridge publish failed, will reopen channel");
                ipc_channel_close(g.stats_ch);
                g.stats_ch = NULL;
                g.stats_retry_after_us = clock_now_us() + 1000000ULL;
            }
        }

        /* Record latency */

        (void)t0;  /* t0 used for future latency tracking */

        /* 简略控制台输出 */
        uint64_t pub = 0, del = 0, drop = 0;
        if (g.bus) message_bus_get_stats(g.bus, &pub, &del, &drop);

        int task_count = 0;
        if (g.scheduler) task_count = scheduler_task_count(g.scheduler);

        /* §11.1: CTE 检查 — CTE > 0.5m 持续 3s 触发 FAIL */
        double cte = g.latest_cte;
        if (fabs(cte) > 0.5) {
            g.cte_fail_timer += period_us * 1e-6;
            if (g.cte_fail_timer > 3.0) {
                LOG_ERROR("monitor", "FAIL: CTE=%.2fm > 0.5m for %.0fs (tracking lost)",
                          cte, g.cte_fail_timer);
            }
        } else {
            g.cte_fail_timer = 0.0;
        }

        LOG_INFO("monitor", "bus pub=%lu del=%lu drop=%lu tasks=%d cte=%.2f",
                 (unsigned long)pub, (unsigned long)del, (unsigned long)drop, task_count, cte);
    }

    LOG_INFO("monitor", "stopped");
    return 0;
}

/* 托管模式虚函数表：仅实现 execute()（完整主循环）。initialize/cleanup 由
 * task_thread_fn 在 execute 前后按需调用，这里不需要——节点初始化在
 * NodePlugin.init，资源释放在 NodePlugin.cleanup。 */
static const TaskInterface monitor_vtable = {
    .execute = monitor_execute,
};

/* ── NodePlugin 实现 ─────────────────────────────────────────── */

static const char* s_inputs[]  = { TOPIC_PERCEPTION_OBSTACLES, TOPIC_VEHICLE_STATE,
                                   "bev/obstacles",         /* 方向一：BEV 影子对比 */
                                   TOPIC_FUSION_LATENCY,
                                   "fusion/localization",   /* L3-P2 定位完整性 */
                                   TOPIC_FLOWENGINE_NODE_INFO,
                                   TOPIC_PLANNING_TRAJECTORY, TOPIC_ROAD_GEOMETRY,
                                   TOPIC_SCENE_FRAME, TOPIC_CONTROL_CTE,
                                   TOPIC_ROAD_TRAFFIC_LIGHTS, "safety/evidence",
                                   TOPIC_ODD_STATE, TOPIC_TOR_STATE,
                                   TOPIC_PREDICTION_TRACKS, NULL };
static const char* s_outputs[] = { "pem/degrade_event", NULL };

static NodePlugin s_plugin;

/* R6 身份锁 + 期望注册表：本 monitor 实例 claim 的 token 与登记的
 * 期望节点名，cleanup 时只释放/撤销自己那一份——被拒的双 monitor
 * 无 token、无登记，清不掉在跑一方的声明与期望表。 */
static uint64_t s_tick_period_token;
static char s_expected_nodes[DEGRADE_MAX_NODES][DEGRADE_NODE_NAME_LEN];
static uint64_t s_expected_tokens[DEGRADE_MAX_NODES];
static int s_expected_node_count;

/* 释放本 monitor 自己 claim 的 tick 周期声明与期望登记份额并清零
 * 静态槽（R8）。cleanup 与 init 共用：重复 init 未 cleanup 时旧
 * token 若被新 claim 直接覆写，旧份额永久泄漏（期望表摘不掉、
 * 周期声明占槽），count 追加还会让清单越滚越长。init 先释放
 * 既有份额再重新登记，静态槽与所有权宣称对齐。 */
static void monitor_release_degrade_claims(void) {
    if (s_tick_period_token != 0) {
        degrade_supervisor_release_tick_period_ms(s_tick_period_token);
        s_tick_period_token = 0;
    }
    for (int i = 0; i < s_expected_node_count; i++) {
        if (s_expected_tokens[i] != 0) {
            degrade_supervisor_release_expected_node(
                s_expected_nodes[i], s_expected_tokens[i]);
            s_expected_tokens[i] = 0;
        }
    }
    s_expected_node_count = 0;
}

static int monitor_init(MessageBus* bus, Transport* transport,
                        DiscoveryManager* discovery, Scheduler* scheduler,
                        const char* params_json) {
    /* 重复 init（未 cleanup）先释放上一轮自己的 degrade claim
     * 份额并清零清单槽，防 token 覆写泄漏、清单追加（R8）。 */
    monitor_release_degrade_claims();
    memset(&g, 0, sizeof(g));
    g.route_lane  = -1;  /* N 车道语义：-1=无导航目标，0=最左车道（有效） */
    g.bus         = bus;
    g.transport   = transport;
    g.discovery   = discovery;
    g.scheduler   = scheduler;
    pthread_mutex_init(&g.safety_evidence_mutex, NULL);

    /* state_file 优先级：显式 env（FLOWENGINE_STATE_FILE /
     * FLOW_TOPOLOGY_FILE）> params.state_file > 默认。旧逻辑 params
     * 无条件覆写 env，pipeline 配置里写死的默认路径把调用方的
     * 隔离路径顶掉，demo 等文件等到 40s 超时自杀（2026-12-21）。 */
    const char* env_sf = getenv("FLOWENGINE_STATE_FILE");
    if (!env_sf || !env_sf[0]) env_sf = getenv("FLOW_TOPOLOGY_FILE");
    const bool state_file_from_env = env_sf && env_sf[0];
    const char* sf = flowengine_state_file();
    snprintf(g.state_file, sizeof(g.state_file), "%s", sf ? sf : "/tmp/flow_topology.json");

    /* behavior_state_json 启动默认值：避免前 0.5s 拓扑 JSON 缺 behavior 段。
     * behavior/state 每 10 帧（0.5s @20Hz）发布一次，在此之前
     * export_dashboard_json 的 g.behavior_state_json[0] == '\0' 导致
     * metrics.behavior 缺失，quick_verify 所有 behavior 字段显示 "?"。 */
    snprintf(g.behavior_state_json, sizeof(g.behavior_state_json),
             "{\"state\":\"NA\",\"committed_lane\":0,\"obs_count\":0}");
    g.control_debug_json[0] = '\0';
    g.planning_debug_json[0] = '\0';
    g.lane_match_json[0] = '\0';
    g.localization_json[0] = '\0';
    g.traversability_json[0] = '\0';
    g.safety_evidence_json[0] = '\0';

    /* samples 环形缓冲初始态 */
    g.samples_head = 0;
    g.samples_count = 0;
    g.last_sample_t = 0.0;

    /* 解析参数 */
    g.frequency_hz = 60.0;  /* 60Hz: 与 flowsim 60Hz 对齐，前端满帧插值 */
    g.lane_width   = 3.5;
    g.lane_count   = 2;
    flow_temp_path(g.pem_log_path, sizeof(g.pem_log_path), "kunautodrive_pem");
    g.pem_last_degrade_level = -1;
    g.pem_last_tor_code = -1;
    g.pem_last_odd_in = -1;
    g.pem_last_mrm_active = -1;
    g.pem_last_degrade_reason = -1;
    g.pem_rotate_sec = 300;
    g.pem_rotate_bytes = 100ULL * 1024 * 1024;
    g.pem_max_segments = 96;  /* 8h at the default 5-minute rotation */
    g.pem_max_total_bytes = 1024ULL * 1024 * 1024;
    g.pem_cpu_critical_pct = 95.0;
    g.pem_mem_critical_pct = 95.0;
    if (params_json) {
        cJSON* root = monitor_cJSON_Parse(params_json);
        if (root) {
            cJSON* item;
            if ((item = cJSON_GetObjectItem(root, "mode")) && cJSON_IsString(item)) {
                g.embedded_mode = strcmp(item->valuestring, "production") == 0 ||
                                  strcmp(item->valuestring, "embedded") == 0;
            }
            if ((item = cJSON_GetObjectItem(root, "pem_log_path")) && cJSON_IsString(item)) {
                snprintf(g.pem_log_path, sizeof(g.pem_log_path), "%s", item->valuestring);
            }
            if ((item = cJSON_GetObjectItem(root, "frequency_hz")) &&
                cJSON_IsNumber(item) && item->valuedouble >= 0.2 &&
                item->valuedouble <= 10.0) {
                g.frequency_hz = item->valuedouble;
                g.frequency_configured = true;
            }
            if ((item = cJSON_GetObjectItem(root,
                                            "expected_heartbeat_nodes")) &&
                cJSON_IsArray(item)) {
                /* 期望节点清单由 pipeline 配置给出（各 pipeline 在场
                 * 节点不同，不写死代码）。只收字符串、超表/非法项
                 * 出声不静默吞。登记动作在参数定稿后统一做。 */
                int n_items = cJSON_GetArraySize(item);
                for (int i = 0; i < n_items; i++) {
                    cJSON* entry = cJSON_GetArrayItem(item, i);
                    if (!cJSON_IsString(entry) ||
                        entry->valuestring[0] == '\0' ||
                        strlen(entry->valuestring) >=
                            DEGRADE_NODE_NAME_LEN ||
                        s_expected_node_count >= DEGRADE_MAX_NODES) {
                        LOG_WARN("monitor",
                                 "expected_heartbeat_nodes[%d] invalid "
                                 "or table full — NOT watched", i);
                        continue;
                    }
                    snprintf(s_expected_nodes[s_expected_node_count++],
                             DEGRADE_NODE_NAME_LEN, "%s",
                             entry->valuestring);
                }
            }
            if ((item = cJSON_GetObjectItem(root, "rotate_sec")) &&
                cJSON_IsNumber(item) && item->valuedouble >= 1.0) {
                g.pem_rotate_sec = (uint64_t)item->valuedouble;
            }
            if ((item = cJSON_GetObjectItem(root, "rotate_mb")) &&
                cJSON_IsNumber(item) && item->valuedouble >= 1.0) {
                g.pem_rotate_bytes =
                    (uint64_t)(item->valuedouble * 1024.0 * 1024.0);
            }
            if ((item = cJSON_GetObjectItem(root, "retain_segments")) &&
                cJSON_IsNumber(item) && item->valuedouble >= 1.0 &&
                item->valuedouble <= 100000.0) {
                g.pem_max_segments = (uint32_t)item->valuedouble;
            }
            if ((item = cJSON_GetObjectItem(root, "retain_mb")) &&
                cJSON_IsNumber(item) && item->valuedouble >= 1.0) {
                g.pem_max_total_bytes =
                    (uint64_t)(item->valuedouble * 1024.0 * 1024.0);
            }
            if ((item = cJSON_GetObjectItem(root, "cpu_critical_pct")) &&
                cJSON_IsNumber(item)) {
                g.pem_cpu_critical_pct = item->valuedouble;
            }
            if ((item = cJSON_GetObjectItem(root, "mem_critical_pct")) &&
                cJSON_IsNumber(item)) {
                g.pem_mem_critical_pct = item->valuedouble;
            }
            if ((item = cJSON_GetObjectItem(root, "state_file")) &&
                cJSON_IsString(item) && item->valuestring[0]) {
                if (state_file_from_env) {
                    if (strcmp(item->valuestring, g.state_file) != 0) {
                        LOG_WARN("monitor",
                                 "params.state_file=%s ignored: env "
                                 "state file %s wins",
                                 item->valuestring, g.state_file);
                    }
                } else {
                    snprintf(g.state_file, sizeof(g.state_file), "%s",
                             item->valuestring);
                }
            }
            if ((item = cJSON_GetObjectItem(root, "lane_width"))) {
                g.lane_width = item->valuedouble;
            }
            if ((item = cJSON_GetObjectItem(root, "lane_count"))) {
                int val = (int)item->valuedouble;
                if (val >= 1 && val <= 8) g.lane_count = val;
            }
            if ((item = cJSON_GetObjectItem(root, "scene_source")) && cJSON_IsString(item)) {
                snprintf(g.scene_source, sizeof(g.scene_source), "%s", item->valuestring);
            }
            cJSON_Delete(root);
        }
    }
    if (g.embedded_mode && !g.frequency_configured) g.frequency_hz = 1.0;

    /* 向判死权威声明 tick 周期（R4）：稀疏门相对声明周期判定。
     * embedded 默认 1Hz tick 间隔 1000ms > 500ms 门下限，不声明则
     * 自动恢复健康窗每 tick 重置、心跳类 L1/L2 永不自动恢复。 */
    {
        int64_t period_ms = (int64_t)(1000.0 / g.frequency_hz + 0.5);
        int64_t gate_ms = 0;
        s_tick_period_token = degrade_supervisor_claim_tick_period_ms(
            period_ms, &gate_ms);
        if (s_tick_period_token == 0) {
            /* 单所有者冲突：已有声明（双 monitor/重复 init 未 cleanup）
             * 保留原值，本声明被拒且无 token——cleanup 时也不会
             * 清掉在跑一方的声明（R6 身份锁）。出声，不假装成功。 */
            LOG_WARN("monitor",
                     "degrade supervisor tick period %lldms REJECTED: "
                     "%lldms already declared, keeping existing",
                     (long long)period_ms,
                     (long long)degrade_supervisor_declared_tick_period_ms());
        } else {
            LOG_INFO("monitor",
                     "degrade supervisor tick period claimed: %lldms "
                     "(sparse gate %lldms)",
                     (long long)period_ms, (long long)gate_ms);
        }
    }
    /* 期望节点注册表（R6 第二块）：从未启动/启动即崩的节点从此
     * 可见判死，不再假健康。未配置清单必须出声——盲区不能静默。 */
    if (s_expected_node_count == 0) {
        LOG_WARN("monitor",
                 "no expected_heartbeat_nodes configured: nodes that "
                 "never start are invisible to the degrade supervisor");
    } else {
        const int64_t now_ms =
            (int64_t)(clock_now_monotonic_wall_us() / 1000ULL);
        int registered = 0;
        for (int i = 0; i < s_expected_node_count; i++) {
            s_expected_tokens[i] =
                degrade_supervisor_claim_expected_node(
                    s_expected_nodes[i], now_ms);
            if (s_expected_tokens[i] != 0)
                registered++;
            else
                LOG_WARN("monitor",
                         "expected node '%s' registration FAILED — "
                         "not watched", s_expected_nodes[i]);
        }
        LOG_INFO("monitor",
                 "expected heartbeat nodes registered: %d/%d "
                 "(startup grace %dms)",
                 registered, s_expected_node_count,
                 DEGRADE_EXPECTED_STARTUP_GRACE_MS);
    }

    /* 创建 state_file 目录 */
    {
        char dir[512];
        snprintf(dir, sizeof(dir), "%s", g.state_file);
        char* slash = strrchr(dir, '/');
        if (slash) { *slash = '\0'; mkdir(dir, 0755); }
    }

    /* sysmon */
    g.sysmon = sysmonitor_create();

    /* §11.1: CTE 监控初始化 */
    g.latest_cte = 0.0;
    g.cte_fail_timer = 0.0;
    g.cte_fail_threshold = 0.5;
    g.cte_fail_timeout = 3.0;

    /* embedded 模式只依赖总线原生统计，不订阅大消息或 scene。 */
    if (!g.embedded_mode) {
    transport_subscribe(transport, TOPIC_PERCEPTION_OBSTACLES, on_obstacles, NULL);
    transport_subscribe(transport, "bev/obstacles", on_bev_obstacles, NULL);
    transport_subscribe(transport, TOPIC_PERCEPTION_TRACKED_OBJECTS, on_tracked_objects, NULL);
    transport_subscribe(transport, "perception/traversability", on_traversability, NULL);
    transport_subscribe(transport, TOPIC_VEHICLE_STATE, on_vehicle_state, NULL);
    transport_subscribe(transport, TOPIC_PLANNING_TRAJECTORY, on_planning_trajectory, NULL);
    transport_subscribe(transport, TOPIC_CONTROL_CTE, on_control_cte, NULL);
    transport_subscribe(transport, TOPIC_ROAD_GEOMETRY, on_road_geometry, NULL);
    transport_subscribe(transport, TOPIC_SCENE_FRAME, on_scene_frame, NULL);
    transport_subscribe(transport, "behavior/state", on_behavior_state, NULL);
    transport_subscribe(transport, TOPIC_CONTROL_DEBUG, on_control_debug, NULL);
    transport_subscribe(transport, TOPIC_PLANNING_DEBUG, on_planning_debug, NULL);
    transport_subscribe(transport, TOPIC_LOCALIZATION_LANE_MATCH, on_lane_match, NULL);
    transport_subscribe(transport, "fusion/localization", on_fusion_localization, NULL);
    transport_subscribe(transport, TOPIC_PERCEPTION_LANES, on_perceived_lanes, NULL);
    transport_subscribe(transport, "safety/evidence", on_safety_evidence, NULL);
    transport_subscribe(transport, TOPIC_PREDICTION_TRACKS, on_prediction_tracks, NULL);
    /* 收集其他节点的自描述广播 (方案B: 数据驱动拓扑感知) */
    transport_subscribe(transport, TOPIC_FLOWENGINE_NODE_INFO, on_node_info, NULL);
    g.node_info_count = 0;
    }

    /* ── L3-P2 EDR：odd/state 与 tor/state 必须**两种模式都订阅** ──
     * 它们原本在 `if (!g.embedded_mode)` 块内，而 EDR 事件只在 embedded
     * （production/PEM）模式下写出 —— 于是"写 PEM 的模式恰恰收不到要记的事件"
     * 这个组合永远不成立，l3_* 事件一条都记不下来（实测：PEM 里只有
     * degrade_transition）。这两条订阅体量极小（10~20Hz 小 JSON），
     * 放在两种模式下都订阅，代价可忽略。 */
    transport_subscribe(transport, TOPIC_ODD_STATE, on_odd_state, NULL);
    transport_subscribe(transport, TOPIC_TOR_STATE, on_tor_state, NULL);

    /* Production PEM also caches the latest end-to-end fusion latency. */
    transport_subscribe(transport, TOPIC_FUSION_LATENCY, on_fusion_latency, NULL);

    discovery_advertise(discovery, TOPIC_PERCEPTION_OBSTACLES, 0x0B5A010Eu, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "bev/obstacles", 0x4BE1DEa3u, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_VEHICLE_STATE,        0x1C0E5A7Eu, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_FUSION_LATENCY,       0x1A7E9C01u, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_ROAD_GEOMETRY,        0x80AD5C12u, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_SCENE_FRAME,          0x5CE4E011u, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_FLOWENGINE_NODE_INFO, 0xF10E10F0u, CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, TOPIC_PREDICTION_TRACKS,    0u,          CAP_SUBSCRIBER, 0);
    discovery_advertise(discovery, "perception/traversability", 0u,         CAP_SUBSCRIBER, 0);

    if (g.embedded_mode) {
        transport_advertise(transport, "pem/degrade_event", 0u);
        if (pem_runtime_init(&g.pem_runtime) != PEM_RUNTIME_OK) {
            LOG_ERROR("monitor", "failed to initialize bounded PEM runtime");
            return -1;
        }
        g.pem_runtime_open = true;
        if (pem_log_open(&g.pem_log, g.pem_log_path, g.pem_rotate_sec,
                         g.pem_rotate_bytes, g.pem_max_segments,
                         g.pem_max_total_bytes) != 0) {
            pem_runtime_destroy(&g.pem_runtime);
            g.pem_runtime_open = false;
            LOG_ERROR("monitor", "failed to initialize PEM log: %s", g.pem_log_path);
            return -1;
        }
        LOG_INFO("monitor", "embedded PEM mode enabled: %s_*.pem (retain=%u files, %.0f MiB)",
                 g.pem_log_path, g.pem_max_segments,
                 (double)g.pem_max_total_bytes / (1024.0 * 1024.0));
    } else {
    /* Open IPC stats bridge for flowmond (publisher) */
    g.stats_ch = stats_bridge_publisher_open();
    if (!g.stats_ch) {
        LOG_WARN("monitor", "stats bridge publisher open failed (flowmond not running yet)");
        g.stats_retry_after_us = clock_now_us() + 1000000ULL;
    } else {
        LOG_INFO("monitor", "stats bridge publisher opened");
        g.stats_retry_after_us = 0;
    }

    /* 同时订阅 stats bridge，聚合其它进程的 bus/topic 统计。
     * flowmond 也会订阅，但 flowmond 的聚合只在 fallback 路径生效；
     * monitor_node 自己聚合后写进 dashboard JSON，保证主路径数据完整。
     * 注意：subscriber 必须在 publisher 之后 open，否则 publisher 端的
     * ipc_channel_publish 会因无 subscriber 而丢弃早期包（可接受，启动竞态）。 */
    pthread_mutex_init(&g.remote_stats_mutex, NULL);
    pthread_mutex_init(&g.vehicle_state_mutex, NULL);
    pthread_mutex_init(&g.debug_cache_mutex, NULL);
    pthread_mutex_init(&g.tracked_mutex, NULL);
    pthread_mutex_init(&g.perceived_mutex, NULL);
    pthread_mutex_init(&g.ego_pose_mutex, NULL);
    pthread_mutex_init(&g.prediction_mutex, NULL);
    g.has_prediction_tracks = 0;
    g.prediction_tracks_json[0] = '\0';
    /* P3 修复：初始化 scene_frame 缓存 mutex，避免未初始化锁行为未定义。
     * on_scene_frame（消息总线线程）写 scene_entities_json，
     * export_dashboard_json（主线程）读同一 buffer。 */
    pthread_mutex_init(&g.scene_frame_mutex, NULL);
    g.stats_sub = stats_bridge_subscriber_open(on_remote_stats, NULL);
    if (g.stats_sub) {
        ipc_channel_start(g.stats_sub);
        LOG_INFO("monitor", "stats bridge subscriber opened (aggregating remote stats)");
    } else {
        LOG_INFO("monitor", "stats bridge subscriber not yet available (single-process mode)");
    }

    /* Open IPC dashboard JSON bridge for flowmond */
    g.dashboard_ch = dashboard_bridge_publisher_open();
    if (!g.dashboard_ch) {
        LOG_WARN("monitor", "dashboard bridge publisher open failed (flowmond not running yet)");
        g.dashboard_retry_after_us = clock_now_us() + 1000000ULL;
    } else {
        LOG_INFO("monitor", "dashboard bridge publisher opened");
        g.dashboard_retry_after_us = 0;
    }
    }

    /* 托管模式：初始化嵌入的 TaskBase 并挂上 vtable。s_plugin.taskbase 在
     * 静态初始化里已指向 &g.taskbase，故此处只需填好其内容。max_frequency_hz
     * 取 g.frequency_hz，与 execute() 内 usleep 周期（1/frequency_hz）一致。 */
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "monitor");
    cfg.priority         = TASK_PRIORITY_NORMAL;
    cfg.max_frequency_hz = g.frequency_hz;
    cfg.enable_stats     = true;
    if (task_base_init(&g.taskbase, &monitor_vtable, &cfg) != 0) {
        LOG_WARN("monitor", "task_base_init failed");
        return -1;
    }

    if (!clock_lockstep_init(&g_lockstep)) {
        LOG_ERROR("monitor",
                  "lock-step register failed — refusing to run "
                  "unsynchronized");
        return -1;
    }
    LOG_INFO("monitor", "initialized (%.0f Hz, state_file=%s)",
             g.frequency_hz, g.state_file);
    return 0;
}

static int monitor_start(void) {
    /* 托管模式：node_start_managed 注册 taskbase 到调度器并派生工作线程跑
     * monitor_execute()。节点不再 pthread_create 自建线程。 */
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_WARN("monitor", "node_start_managed failed: %d", rc);
        return rc;
    }
    LOG_INFO("monitor", "started (managed)");
    node_announce_self(g.transport, &s_plugin);
    return 0;
}

static void monitor_stop(void) {
    clock_lockstep_deinit(&g_lockstep);
    /* task_stop 置 should_stop=true 并 join 工作线程（monitor_execute 随即退出）。 */
    task_stop(&g.taskbase);
}
static void monitor_cleanup(void) {
    clock_lockstep_deinit(&g_lockstep);
    /* stop() 已 join 线程；此处再 task_stop 一次作幂等保险（STOPPED 态直接
     * 返回 0），随后释放 TaskBase 资源。sysmon / IPC 通道 / remote_stats_mutex
     * 与 taskbase 无关，保持原有清理流程不变。 */
    task_stop(&g.taskbase);
    /* 凭 token 释放自己的 tick 周期声明、撤销自己登记的期望节点：
     * 被拒的双 monitor 无 token/无登记，cleanup 动不了在跑一方。
     * stop 不清——stop 后直接 start 时声明与期望表仍须生效。 */
    monitor_release_degrade_claims();
    task_base_destroy(&g.taskbase);
    /* close 传播（⑯ R6）：只在 embedded PEM 真打开时 close 并查
     * 返回值；旧实现无条件 close（未打开时对零初始化结构调用）
     * 且忽略失败，尾记录/保留失败静默消失。 */
    if (g.pem_runtime_open && pem_log_close(&g.pem_log) != 0)
        LOG_ERROR("monitor",
                  "PEM log close failed at cleanup (stream/prune "
                  "failure latched or tail not durable): "
                  "prune_failures=%llu",
                  (unsigned long long)g.pem_log.prune_failures);
    if (g.pem_runtime_open) {
        pem_runtime_destroy(&g.pem_runtime);
        g.pem_runtime_open = false;
    }
    if (g.sysmon) { sysmonitor_destroy(g.sysmon); g.sysmon = NULL; }
    /* 释放 export_dashboard_json 的进程快照缓存并复位节流状态，
     * 同进程重 init（dlclose 后重载/重启）从干净状态重新分配。 */
    free(psnaps);
    psnaps = NULL;
    pproc_count = 0;
    psnaps_last_scan_us = 0;
    free(g.registry_json_cache);
    g.registry_json_cache = NULL;
    if (g.stats_sub) { ipc_channel_stop(g.stats_sub); ipc_channel_close(g.stats_sub); g.stats_sub = NULL; }
    if (g.stats_ch) { ipc_channel_close(g.stats_ch); g.stats_ch = NULL; }
    if (g.dashboard_ch) { ipc_channel_close(g.dashboard_ch); g.dashboard_ch = NULL; }
    pthread_mutex_destroy(&g.remote_stats_mutex);
    pthread_mutex_destroy(&g.vehicle_state_mutex);
    pthread_mutex_destroy(&g.safety_evidence_mutex);
    pthread_mutex_destroy(&g.scene_frame_mutex);
    pthread_mutex_destroy(&g.prediction_mutex);
    LOG_INFO("monitor", "cleanup done");
}
static int  monitor_health(void)        { return 0; }

static NodePlugin s_plugin = {
    .api_version   = NODE_PLUGIN_API_VERSION,
    .name          = "monitor",
    .version       = "1.0.0",
    .description   = "System monitor + dashboard JSON exporter",
    .input_topics  = s_inputs,
    .output_topics = s_outputs,
    .init          = monitor_init,
    .start         = monitor_start,
    .stop          = monitor_stop,
    .cleanup       = monitor_cleanup,
    .health        = monitor_health,
    .taskbase      = &g.taskbase,   /* v2: 托管模式钩子，指向嵌入的 TaskBase */
};

NodePlugin* node_get_plugin(void) { return &s_plugin; }
