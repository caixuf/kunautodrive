/**
 * flow_launcher.c — FlowEngine 纯配置驱动启动器
 *
 * 设计意图: 这是整个项目的「生产入口」。
 *
 * 核心原则:
 *   - 启动器不含任何业务逻辑，只读配置文件
 *   - 节点是独立 .so 插件，通过 dlopen + NodePlugin 接口加载
 *   - pipeline 拓扑、启动顺序、参数全部在 config/pipeline.json 里声明
 *
 * 对比 CyberRT / ROS2:
 *   CyberRT: mainboard + dag 配置文件 → dlopen 加载 Component
 *   FlowEngine: flow_launcher + pipeline.json → dlopen 加载 NodePlugin
 *
 * 用法:
 *   ./build/bin/flow_launcher config/pipeline.json [--duration 30]
 *   ./build/bin/flow_launcher config/pipeline.json --multi [--duration 30]
 *
 * 目录结构:
 *   config/pipeline.json        — pipeline 声明
 *   modules/adas_nodes 下的 .so — 节点插件（感知/融合/规划/控制/监控）
 *   include/node_plugin.h       — NodePlugin 接口定义
 */

#include "fp_env.h"
#include "fault_inject.h"   /* L3-P2: env 驱动的故障注入 */
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <errno.h>
#include <time.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <fcntl.h>
#if defined(__linux__)
#include <sys/prctl.h>
#include <dirent.h>
#endif

#include "logger.h"
#include "node_plugin.h"
#include "message_bus.h"
#include "transport.h"
#include "discovery.h"
#include "scheduler.h"
#include "flow_registry.h"
#include "config_manager.h"
#include "bag.h"
#include "adas_msgs_gen.h"
#include "crash_handler.h"
#include "param_bridge.h"
#include "param_registry.h"   /* param_count() — 启动日志报告已注册参数数 */
#include "clock_service.h"
#include "error_codes.h"
#include "hook_watchdog.h"

/* ── 节点描述 ──────────────────────────────────────────────── */

/* 节点生命周期显式状态机（⑥ R6 第二块）：此前状态靠 started/failed/
 * reaped/ready/plugin/pid 多个 bool 拼，钩子调用顺序无守卫——cleanup
 * 调两次、未 init 先 cleanup、stop 后再 start 都只能靠调用点自觉。
 * 现在 progression 单一真相源是 lifecycle 枚举，钩子只能经 wrapper
 * 调用且 wrapper 校验前置状态，非法转移显式记 violation 并拒绝执行
 * 钩子（防 double-cleanup / use-after-unload 类事故），收尾 audit
 * 发现节点停在 STARTED/SPAWNED/READY（泄漏 progression）同样非零。
 * failed bool 是正交的「结果记账」（ledger 吸收态），不是 progression
 * 的第二真相源：失败节点仍沿 progression 走完 stop/cleanup/reap。
 *
 * dlopen: CONFIGURED → LOADED → INITED → STARTED → STOPPED → CLEANED
 *                   ↘ PARKED / REPLAY_DISABLED（终态，不加载）
 *         LOADED → UNLOADED（符号/校验/init 失败后 dlclose，不调 cleanup：
 *                   init 未成功时插件资源状态未知，cleanup 契约要求
 *                   init 成功后才可调用，见 node_plugin.h）
 *         INITED → CLEANED（未 start 的回收）；INITED → STOPPED
 *                   （start 失败后的 stop，插件可能已部分启动线程）
 * multi:  CONFIGURED → SPAWNED → READY → EXITED → REAPED
 *                   ↘ PARKED / REPLAY_DISABLED；SPAWNED → EXITED → REAPED */
typedef enum {
    LC_CONFIGURED = 0,
    LC_PARKED,
    LC_REPLAY_DISABLED,
    LC_LOADED,
    LC_INITED,
    LC_STARTED,
    LC_STOPPED,
    LC_CLEANED,
    LC_UNLOADED,
    LC_SPAWNED,
    LC_READY,
    LC_EXITED,
    LC_REAPED
} NodeLifecycle;

#define MAX_NODES 32
#define MAX_TOPICS_PER_NODE 16
#define MAX_DEPS_PER_NODE 8
typedef struct {
    char name[64];
    char library[256];
    char params_json[1024];
    int  stagger_after_ms;
    /* 启动契约（2026-12-18 ⑥ 第一刀）：
     *   optional=false（缺省）= 必需节点，任一启动失败 launcher 非零退出
     *     并点名，不许部分节点没起来还报 all running 退 0；
     *   optional=true 须配置显式声明，失败只降级并在摘要中点名；
     *   auto_start=false 显式声明才不启动（缺省 true）；
     *   depends 决定启动顺序（拓扑排序），未知依赖/环在启动前报错。 */
    bool optional;
    bool auto_start;
    char depends[MAX_DEPS_PER_NODE][64];
    int  depends_count;
    bool has_scheduling;   /* 宿主未实现：声明即启动前明确报错 */
    bool has_resources;    /* 同上 */
    bool has_priority;     /* 顶层 priority 显式声明（含 0）：同上 */
    int  priority;
    /* 输入/输出 topics（从 pipeline.json 解析）*/
    char inputs[MAX_TOPICS_PER_NODE][64];
    char outputs[MAX_TOPICS_PER_NODE][64];
    int  input_count;
    int  output_count;
    /* dlopen 模式 */
    void*       lib_handle;
    NodePlugin* plugin;
    bool        started;       /* start() 已成功 */
    bool        failed;        /* 本轮启动/运行失败（已点名） */
    /* 多进程模式 */
    pid_t       pid;
    bool        reaped;        /* 子进程已被 waitpid 回收，禁止再 kill */
    bool        ledger_counted;/* 失败已记账（吸收态，防重复计数/点名） */
    int         ready_fd;      /* host start 成功回执 pipe 读端，-1=无 */
    bool        ready;         /* host 已报告 init+start 成功 */
    uint64_t    term_sent_us;  /* 级联/关停 SIGTERM 时刻（升级 SIGKILL 用） */
    uint64_t    orphan_term_us;/* 组长已回收但进程组残留时 SIGTERM 时刻 */
    uint64_t    leader_starttime;/* /proc/<pid>/stat starttime，身份绑定防 pgid/pid 复用误杀 */
    bool        leader_identity_warned; /* 身份读不到已点名（per-node，⑥ R10 两席 G3） */
    bool        replay_disabled;
    NodeLifecycle lifecycle;   /* progression 单一真相源（见上枚举注释） */
} NodeDesc;

static volatile int g_running = 1;
static NodeDesc g_nodes[MAX_NODES];
static int      g_node_count = 0;

static void sig_handler(int sig) { (void)sig; g_running = 0; }

static bool g_lifecycle_violation = false;

static const char* lifecycle_name(NodeLifecycle lc) {
    switch (lc) {
    case LC_CONFIGURED: return "CONFIGURED";
    case LC_PARKED: return "PARKED";
    case LC_REPLAY_DISABLED: return "REPLAY_DISABLED";
    case LC_LOADED: return "LOADED";
    case LC_INITED: return "INITED";
    case LC_STARTED: return "STARTED";
    case LC_STOPPED: return "STOPPED";
    case LC_CLEANED: return "CLEANED";
    case LC_UNLOADED: return "UNLOADED";
    case LC_SPAWNED: return "SPAWNED";
    case LC_READY: return "READY";
    case LC_EXITED: return "EXITED";
    case LC_REAPED: return "REAPED";
    }
    return "?";
}

static bool lifecycle_transition_allowed(NodeLifecycle from,
                                         NodeLifecycle to) {
    switch (from) {
    case LC_CONFIGURED:
        return to == LC_PARKED || to == LC_REPLAY_DISABLED ||
               to == LC_LOADED || to == LC_SPAWNED;
    case LC_LOADED:
        return to == LC_INITED || to == LC_UNLOADED;
    case LC_INITED:
        return to == LC_STARTED || to == LC_STOPPED || to == LC_CLEANED;
    case LC_STARTED:
        return to == LC_STOPPED;
    case LC_STOPPED:
        return to == LC_CLEANED;
    case LC_SPAWNED:
        return to == LC_READY || to == LC_EXITED;
    case LC_READY:
        return to == LC_EXITED;
    case LC_EXITED:
        return to == LC_REAPED;
    default:
        return false;  /* PARKED/REPLAY_DISABLED/CLEANED/UNLOADED/REAPED 终态 */
    }
}

/* 非法转移不静默：记 violation（收尾非零）并拒绝，状态保持原样，
 * 调用方不得把拒绝当成功继续推进。 */
static bool node_lifecycle_transition(NodeDesc* nd, NodeLifecycle to,
                                      const char* why) {
    if (!lifecycle_transition_allowed(nd->lifecycle, to)) {
        LOG_ERROR("launcher",
                  "node '%s' illegal lifecycle transition %s -> %s (%s) "
                  "— refused, exit will be nonzero",
                  nd->name, lifecycle_name(nd->lifecycle),
                  lifecycle_name(to), why);
        g_lifecycle_violation = true;
        return false;
    }
    nd->lifecycle = to;
    return true;
}

/* 钩子 wrapper：唯一合法调用面。直接 nd->plugin->init/start/stop/
 * cleanup 散点调用已全部收口到此（grep 可核），前置状态不对时
 * 拒绝执行钩子本身——double cleanup / 未 init cleanup 在机制层
 * 不可能发生，而不是靠每个退出路径数对次数。 */
static int node_call_init(NodeDesc* nd, MessageBus* bus,
                          Transport* transport, DiscoveryManager* discovery,
                          Scheduler* scheduler, const char* params) {
    if (nd->lifecycle != LC_LOADED || !nd->plugin) {
        LOG_ERROR("launcher",
                  "node '%s' init() refused in lifecycle %s — exit "
                  "will be nonzero", nd->name,
                  lifecycle_name(nd->lifecycle));
        g_lifecycle_violation = true;
        return -1;
    }
    HookWatchdog wd;
    hook_watchdog_arm(&wd, nd->name, "init()");
    int rc = nd->plugin->init(bus, transport, discovery, scheduler, params);
    hook_watchdog_disarm(&wd);
    if (rc == 0) node_lifecycle_transition(nd, LC_INITED, "init ok");
    return rc;
}

static int node_call_start(NodeDesc* nd) {
    if (nd->lifecycle != LC_INITED || !nd->plugin) {
        LOG_ERROR("launcher",
                  "node '%s' start() refused in lifecycle %s — exit "
                  "will be nonzero", nd->name,
                  lifecycle_name(nd->lifecycle));
        g_lifecycle_violation = true;
        return -1;
    }
    HookWatchdog wd;
    hook_watchdog_arm(&wd, nd->name, "start()");
    int rc = nd->plugin->start();
    hook_watchdog_disarm(&wd);
    if (rc == 0) {
        node_lifecycle_transition(nd, LC_STARTED, "start ok");
        nd->started = true;
    }
    return rc;
}

static void node_call_stop(NodeDesc* nd) {
    /* STARTED 正常 stop；INITED 是 start 失败后的 stop（插件可能
     * 已部分启动线程，必须给它收尾机会，契约见 node_plugin.h）。 */
    if ((nd->lifecycle != LC_STARTED && nd->lifecycle != LC_INITED) ||
        !nd->plugin) {
        LOG_ERROR("launcher",
                  "node '%s' stop() refused in lifecycle %s — exit "
                  "will be nonzero", nd->name,
                  lifecycle_name(nd->lifecycle));
        g_lifecycle_violation = true;
        return;
    }
    HookWatchdog wd;
    hook_watchdog_arm(&wd, nd->name, "stop()");
    nd->plugin->stop();
    hook_watchdog_disarm(&wd);
    nd->started = false;
    node_lifecycle_transition(nd, LC_STOPPED, "stop");
}

static void node_call_cleanup(NodeDesc* nd) {
    if ((nd->lifecycle != LC_INITED && nd->lifecycle != LC_STOPPED) ||
        !nd->plugin) {
        LOG_ERROR("launcher",
                  "node '%s' cleanup() refused in lifecycle %s — exit "
                  "will be nonzero", nd->name,
                  lifecycle_name(nd->lifecycle));
        g_lifecycle_violation = true;
        return;
    }
    HookWatchdog wd;
    /* 托管任务先收口（join+注销），再让插件 cleanup free 上下文；
     * 顺序反了调度器 entry 悬垂（见 node_stop_managed）。 */
    node_stop_managed(nd->plugin);
    hook_watchdog_arm(&wd, nd->name, "cleanup()");
    nd->plugin->cleanup();
    hook_watchdog_disarm(&wd);
    nd->plugin = NULL;  /* 置空防二次 cleanup 摸到已释放插件状态 */
    node_lifecycle_transition(nd, LC_CLEANED, "cleanup");
}

/* 收尾 audit：progression 泄漏（停在任一非终态 LOADED/INITED/
 * STARTED/STOPPED/SPAWNED/READY/EXITED）或任一非法转移都使退出
 * 非零；全集计数打日志作验收证据（⑥ R7 架构席 G1：此前只查
 * STARTED/SPAWNED/READY，停在 INITED 未 cleanup 照样 leaked=0，
 * dlclose 拒绝也只剩日志）。CONFIGURED/PARKED/REPLAY_DISABLED/
 * CLEANED/UNLOADED/REAPED 是合法终点（未尝试/parked/replay/
 * 已回收），不误报。早退路径同样跑 audit 留证据。 */
static bool lifecycle_audit(const char* mode) {
    int counts[LC_REAPED + 1] = {0};
    int leaked = 0;
    for (int i = 0; i < g_node_count; i++) {
        counts[g_nodes[i].lifecycle]++;
        if (g_nodes[i].lifecycle == LC_LOADED ||
            g_nodes[i].lifecycle == LC_INITED ||
            g_nodes[i].lifecycle == LC_STARTED ||
            g_nodes[i].lifecycle == LC_STOPPED ||
            g_nodes[i].lifecycle == LC_SPAWNED ||
            g_nodes[i].lifecycle == LC_READY ||
            g_nodes[i].lifecycle == LC_EXITED) {
            leaked++;
            LOG_ERROR("launcher",
                      "node '%s' lifecycle leaked in %s at %s shutdown",
                      g_nodes[i].name,
                      lifecycle_name(g_nodes[i].lifecycle), mode);
        }
    }
    LOG_INFO("launcher",
             "lifecycle audit (%s): configured=%d parked=%d replay=%d "
             "loaded=%d inited=%d started=%d stopped=%d cleaned=%d "
             "unloaded=%d spawned=%d ready=%d exited=%d reaped=%d "
             "leaked=%d violation=%d",
             mode, counts[LC_CONFIGURED], counts[LC_PARKED],
             counts[LC_REPLAY_DISABLED], counts[LC_LOADED],
             counts[LC_INITED], counts[LC_STARTED], counts[LC_STOPPED],
             counts[LC_CLEANED], counts[LC_UNLOADED],
             counts[LC_SPAWNED], counts[LC_READY], counts[LC_EXITED],
             counts[LC_REAPED], leaked,
             g_lifecycle_violation ? 1 : 0);
    return leaked == 0 && !g_lifecycle_violation;
}

typedef struct {
    const char* bag_path;
    const char* topic_filter;
    double      speed;
    uint64_t    start_offset_us;
    uint64_t    end_offset_us;
    bool        loop;
    bool        enabled;
    bool        allow_legacy;  /* 默认 strict 回放，显式才放行降级 */
    BagReader*  reader;        /* 全程单 reader：strict 快照只拷一份，
                                  prepare/pre-advertise/run_replay 共用，
                                  main 收尾统一 close */
    char        selected_topics[64][64];
    int         selected_topic_count;
} ReplayConfig;

typedef struct {
    bool        use_ipc;
    MessageBus* bus;
    Transport*  transport;
} ReplayPublishCtx;

typedef struct {
    bool     use_deadline;
    uint64_t deadline_wall_us;
} ReplayStopCtx;

/* ── 加载配置 (统一使用 config_manager) ──────────────────────── */

static int find_node_index(const char* name) {
    for (int i = 0; i < g_node_count; i++)
        if (strcmp(g_nodes[i].name, name) == 0) return i;
    return -1;
}

/**
 * 启动契约校验 + depends 拓扑排序（启动任何节点之前执行）。
 *
 * 此前 depends/auto_start/scheduling/resources/priority 被 parse_pipeline
 * 全部丢弃：写了不生效且无提示。现在口径钉死：
 *   - depends：实现。按拓扑序启动（同层保持配置书写顺序）；依赖不存在、
 *     自依赖、成环、依赖 auto_start=false 的节点 → 启动前报错点名。
 *     depends 保证启动顺序，且 multi 模式下依赖者 spawn 前等被依赖者
 *     报告 init+start 成功（readiness pipe，有界 settle）；但不保证
 *     订阅/服务就绪，需要服务就绪语义的节点须自己等 topic/服务。
 *   - auto_start=false：实现。不启动该节点并在日志明示；parked 节点
 *     声明 scheduling/resources/priority 不拖死整批（不运行就不校验
 *     未实现字段），其 depends 也不参与环/未知校验。
 *   - scheduling / resources / 顶层 priority：宿主未实现（dlopen 模式
 *     节点自管线程，宿主无从施加亲和/配额）。声明即报错点名，拒绝
 *     启动，禁止静默吞掉让操作者以为已生效。
 * @return 0 合格；-1 契约违反（已 LOG_ERROR 点名）
 */
static int validate_and_order_nodes(void) {
    for (int i = 0; i < g_node_count; i++) {
        NodeDesc* nd = &g_nodes[i];
        if (!nd->auto_start) continue;  /* parked：不运行，未实现字段不拖死整批 */
        if (nd->has_scheduling || nd->has_resources || nd->has_priority) {
            LOG_ERROR("launcher",
                      "node '%s' declares %s%s%s but the host does not "
                      "implement it — refusing to start instead of silently "
                      "ignoring it; remove the field or implement it in the host",
                      nd->name,
                      nd->has_scheduling ? "scheduling " : "",
                      nd->has_resources ? "resources " : "",
                      nd->has_priority ? "priority" : "");
            return -1;
        }
        for (int d = 0; d < nd->depends_count; d++) {
            if (strcmp(nd->depends[d], nd->name) == 0) {
                LOG_ERROR("launcher", "node '%s' depends on itself", nd->name);
                return -1;
            }
            int dep = find_node_index(nd->depends[d]);
            if (dep < 0) {
                LOG_ERROR("launcher",
                          "node '%s' depends on unknown node '%s'",
                          nd->name, nd->depends[d]);
                return -1;
            }
            if (nd->auto_start && !g_nodes[dep].auto_start) {
                LOG_ERROR("launcher",
                          "node '%s' depends on '%s' but '%s' has "
                          "auto_start=false and will not run",
                          nd->name, nd->depends[d], nd->depends[d]);
                return -1;
            }
        }
    }

    /* Kahn 拓扑排序：每轮按配置顺序挑入度为 0 的节点，保证同层顺序
     * 与书写顺序一致，depends 只把被依赖者提前。 */
    int order[MAX_NODES];
    int indeg[MAX_NODES];
    bool placed[MAX_NODES] = {false};
    for (int i = 0; i < g_node_count; i++)
        indeg[i] = g_nodes[i].auto_start ? g_nodes[i].depends_count : 0;
    int placed_count = 0;
    while (placed_count < g_node_count) {
        int pick = -1;
        for (int i = 0; i < g_node_count; i++) {
            if (!placed[i] && indeg[i] == 0) { pick = i; break; }
        }
        if (pick < 0) {
            char names[512] = "";
            for (int i = 0; i < g_node_count; i++) {
                if (placed[i]) continue;
                if (names[0]) strncat(names, ", ", sizeof(names) - strlen(names) - 1);
                strncat(names, g_nodes[i].name, sizeof(names) - strlen(names) - 1);
            }
            LOG_ERROR("launcher", "depends cycle among node(s): %s", names);
            return -1;
        }
        placed[pick] = true;
        order[placed_count++] = pick;
        for (int i = 0; i < g_node_count; i++) {
            if (placed[i]) continue;
            for (int d = 0; d < g_nodes[i].depends_count; d++)
                if (strcmp(g_nodes[i].depends[d], g_nodes[pick].name) == 0)
                    indeg[i]--;
        }
    }
    NodeDesc sorted[MAX_NODES];
    for (int i = 0; i < g_node_count; i++) sorted[i] = g_nodes[order[i]];
    memcpy(g_nodes, sorted, sizeof(NodeDesc) * (size_t)g_node_count);
    return 0;
}

static int parse_pipeline(const char* path, int* stagger_ms_out) {
    LauncherConfig* cfg = config_load(path);
    if (!cfg) {
        LOG_ERROR("launcher", "failed to load config: %s", path);
        return -1;
    }

    *stagger_ms_out = 300;  /* default stagger */

    g_node_count = 0;
    for (int i = 0; i < cfg->process_count; i++) {
        ProcessConfig* pc = &cfg->processes[i];
        if (!pc->name[0]) {
            LOG_ERROR("launcher",
                      "process #%d in %s has no name — refusing to start",
                      i + 1, path);
            config_free(cfg);
            return -1;
        }
        if (g_node_count >= MAX_NODES) {
            LOG_ERROR("launcher",
                      "node limit (%d) exceeded by node '%s' (%d processes) — "
                      "refusing to silently drop the rest",
                      MAX_NODES, pc->name, cfg->process_count);
            config_free(cfg);
            return -1;
        }
        if (find_node_index(pc->name) >= 0) {
            LOG_ERROR("launcher", "duplicate node name '%s' in %s — "
                      "refusing to start", pc->name, path);
            config_free(cfg);
            return -1;
        }
        if (pc->parse_error[0]) {
            LOG_ERROR("launcher", "node '%s': config %s — refusing to "
                      "start instead of silently ignoring the field",
                      pc->name, pc->parse_error);
            config_free(cfg);
            return -1;
        }
        NodeDesc* nd = &g_nodes[g_node_count];
        memset(nd, 0, sizeof(*nd));
        nd->stagger_after_ms = *stagger_ms_out;
        nd->pid = -1;
        nd->ready_fd = -1;

        snprintf(nd->name, sizeof(nd->name), "%s", pc->name);
        snprintf(nd->library, sizeof(nd->library), "%s", pc->library_path);
        nd->optional = pc->optional;
        nd->auto_start = pc->auto_start;
        nd->has_scheduling = pc->has_scheduling;
        nd->has_resources = pc->has_resources;
        nd->has_priority = pc->has_priority;
        nd->priority = pc->priority;
        /* 超限检查必须看声明真值：config 层存储已截到上限，
         * 只看 depends_count/topic count 时检查永不触发（死代码）。 */
        if (pc->depends_declared_count > MAX_DEPS_PER_NODE) {
            LOG_ERROR("launcher", "node '%s': depends count %d exceeds "
                      "limit %d — refusing to truncate",
                      nd->name, pc->depends_declared_count, MAX_DEPS_PER_NODE);
            config_free(cfg);
            return -1;
        }
        for (int d = 0; d < pc->depends_count; d++)
            snprintf(nd->depends[nd->depends_count++], 64, "%s", pc->depends[d]);

        /* Map publish → outputs, subscribe → inputs (from node's perspective) */
        if (pc->subscribe_declared_count > MAX_TOPICS_PER_NODE ||
            pc->publish_declared_count > MAX_TOPICS_PER_NODE) {
            LOG_ERROR("launcher",
                      "node '%s': topic count exceeds limit %d "
                      "(subscribe=%d publish=%d) — refusing to truncate",
                      nd->name, MAX_TOPICS_PER_NODE,
                      pc->subscribe_declared_count, pc->publish_declared_count);
            config_free(cfg);
            return -1;
        }
        for (int k = 0; k < pc->subscribe_count; k++)
            snprintf(nd->inputs[nd->input_count++], 64, "%s", pc->subscribe[k].topic);
        for (int k = 0; k < pc->publish_count; k++)
            snprintf(nd->outputs[nd->output_count++], 64, "%s", pc->publish[k].topic);

        /* Copy params */
        if (pc->params[0])
            snprintf(nd->params_json, sizeof(nd->params_json), "%s", pc->params);

        g_node_count++;
    }

    if (validate_and_order_nodes() != 0) {
        config_free(cfg);
        return -1;
    }

    LOG_INFO("launcher", "config loaded: %d nodes (from %d processes)",
             g_node_count, cfg->process_count);
    LOG_INFO("launcher", "pipeline profile: %s",
             cfg->profile[0] ? cfg->profile : "default");
    if (cfg->profile[0] && strcmp(cfg->profile, "default") != 0) {
        LOG_WARN("launcher",
                 "profile='%s' is NOT the default demo path "
                 "(experimental/hw may omit classic control or use dry-run adapters)",
                 cfg->profile);
        if (strcmp(cfg->profile, "experimental") == 0) {
            LOG_WARN("launcher",
                     "experimental profile: treat cortex/direct_ctrl as shadow-adjacent; "
                     "do not assume production safety gating");
        }
    }
    config_free(cfg);
    return g_node_count;
}

static bool replay_stop_requested(void* user_data) {
    ReplayStopCtx* stop = (ReplayStopCtx*)user_data;
    if (!g_running) return true;
    if (stop && stop->use_deadline &&
        clock_now_monotonic_wall_us() >= stop->deadline_wall_us)
        return true;
    return false;
}

static int replay_publish_cb(const Message* msg, void* user_data) {
    ReplayPublishCtx* ctx = (ReplayPublishCtx*)user_data;
    if (!ctx || !msg) return ERR_INVALID_PARAM;
    if (ctx->use_ipc) {
        return transport_publish(ctx->transport, msg->topic,
                                 message_bus_message_data(msg), msg->data_size);
    }
    return message_bus_publish(ctx->bus, msg->topic, msg->sender,
                               message_bus_message_data(msg), msg->data_size);
}

static bool topic_equals(const char* a, const char* b) {
    return a && b && strcmp(a, b) == 0;
}

static bool replay_topic_selected(const ReplayConfig* replay, const char* topic) {
    if (!replay || !replay->enabled) return false;
    if (!topic) return false;
    if (!replay->topic_filter || !replay->topic_filter[0] ||
        strcmp(replay->topic_filter, "*") == 0)
        return true;
    return strcmp(replay->topic_filter, topic) == 0;
}

static int replay_consumer_count(const char* topic) {
    int consumers = 0;
    for (int i = 0; i < g_node_count; i++) {
        if (g_nodes[i].replay_disabled) continue;
        for (int j = 0; j < g_nodes[i].input_count; j++) {
            if (topic_equals(g_nodes[i].inputs[j], topic))
                consumers++;
        }
    }
    return consumers;
}

/* 打开（或复用）回放 reader。strict 快照整份拷贝不便宜，
 * prepare 枚举 topic、multi 预 advertise、run_replay 播放三处
 * 共用同一 reader，一趟启动只拷一份；所有权在 ReplayConfig，
 * 调用方不 close，main 收尾 replay_close_reader 统一释放。
 * play/get_topics/get_type_info 均自行定位/恢复文件位置，
 * 顺序复用安全。 */
static BagReader* replay_open_reader(ReplayConfig* replay) {
    if (!replay->reader) {
        replay->reader = replay->allow_legacy
                             ? bag_reader_open(replay->bag_path)
                             : bag_reader_open_strict(replay->bag_path);
    }
    return replay->reader;
}

static void replay_close_reader(ReplayConfig* replay) {
    if (replay && replay->reader) {
        bag_reader_close(replay->reader);
        replay->reader = NULL;
    }
}

static int prepare_replay_nodes(ReplayConfig* replay,
                                char* error, size_t error_size) {
    if (!replay || !replay->enabled) return ERR_OK;
    if (!replay->bag_path) return ERR_INVALID_PARAM;
    replay->selected_topic_count = 0;

    BagReader* reader = replay_open_reader(replay);
    if (!reader) {
        snprintf(error, error_size,
                 "cannot open replay bag '%s'%s", replay->bag_path,
                 replay->allow_legacy
                     ? ""
                     : " (strict: not a complete full-crc recording; "
                       "pass --replay-allow-legacy to replay "
                       "degraded/legacy explicitly)");
        return ERR_IO;
    }

    /* 默认 strict 已拒绝降级；--replay-allow-legacy 放行时
     * INCOMPLETE/低完整性仍显式 WARN，不冒充完整录制。 */
    BagIntegrityLevel level = BAG_INTEGRITY_NONE;
    uint32_t bag_flags = 0;
    if (bag_reader_integrity(reader, &level, &bag_flags) == 0 &&
        (level != BAG_INTEGRITY_FULL_CRC || bag_flags != 0)) {
        LOG_WARN("launcher",
                 "replay bag '%s' is not a complete verified recording: "
                 "integrity=%s flags=0x%x%s%s",
                 replay->bag_path, bag_integrity_level_name(level),
                 bag_flags,
                 (bag_flags & BAG_FLAG_INCOMPLETE) ? " INCOMPLETE" : "",
                 (bag_flags & BAG_FLAG_INDEX_PARTIAL) ? " INDEX_PARTIAL"
                                                      : "");
    }

    char bag_topics[64][64];
    int total_topics = bag_reader_get_topics(reader, bag_topics, 64, NULL);
    if (total_topics < 0) {
        snprintf(error, error_size, "cannot enumerate replay topics from '%s'",
                 replay->bag_path);
        return ERR_IO;
    }

    int selected = 0;
    for (int i = 0; i < total_topics && selected < 64; i++) {
        if (!replay_topic_selected(replay, bag_topics[i])) continue;
        snprintf(replay->selected_topics[selected++], 64, "%s", bag_topics[i]);
    }

    replay->selected_topic_count = selected;
    if (selected == 0) {
        snprintf(error, error_size,
                 "replay topic filter matched no bag topics%s%s",
                 replay->topic_filter ? ": " : "",
                 replay->topic_filter ? replay->topic_filter : "");
        return ERR_NOT_FOUND;
    }

    for (int i = 0; i < g_node_count; i++) g_nodes[i].replay_disabled = false;

    for (int i = 0; i < g_node_count; i++) {
        NodeDesc* nd = &g_nodes[i];
        int overlap = 0;
        int blocking = 0;

        for (int out = 0; out < nd->output_count; out++) {
            bool supplied_by_bag = false;
            for (int rt = 0; rt < selected; rt++) {
                if (topic_equals(nd->outputs[out], replay->selected_topics[rt])) {
                    supplied_by_bag = true;
                    overlap++;
                    break;
                }
            }
            if (!supplied_by_bag && replay_consumer_count(nd->outputs[out]) > 0)
                blocking++;
        }

        if (overlap == 0) continue;
        if (blocking == 0) {
            nd->replay_disabled = true;
            LOG_INFO("launcher", "replay auto-skip node '%s' (bag supplies its live outputs)",
                     nd->name);
            continue;
        }

        char missing[256] = "";
        for (int out = 0; out < nd->output_count; out++) {
            bool supplied_by_bag = false;
            for (int rt = 0; rt < selected; rt++) {
                if (topic_equals(nd->outputs[out], replay->selected_topics[rt])) {
                    supplied_by_bag = true;
                    break;
                }
            }
            if (!supplied_by_bag && replay_consumer_count(nd->outputs[out]) > 0) {
                if (missing[0]) strncat(missing, ", ", sizeof(missing) - strlen(missing) - 1);
                strncat(missing, nd->outputs[out], sizeof(missing) - strlen(missing) - 1);
            }
        }
        snprintf(error, error_size,
                 "replay topic(s) would duplicate live node '%s', but it also publishes required non-bag topic(s): %s",
                 nd->name, missing[0] ? missing : "(unknown)");
        return ERR_INVALID_PARAM;
    }

    return ERR_OK;
}

static int advertise_replay_topics(Transport* transport,
                                   BagReader* reader,
                                   char replay_topics[][64],
                                   int replay_topic_count) {
    if (!transport || !reader) return ERR_INVALID_PARAM;
    for (int i = 0; i < replay_topic_count; i++) {
        uint32_t type_id = 0;
        uint8_t schema_ver = 0;
        if (bag_reader_get_type_info(reader, replay_topics[i], &type_id, &schema_ver) != 0) {
            type_id = 0;
        }
        (void)schema_ver;
        int rc = transport_advertise(transport, replay_topics[i], type_id);
        if (rc != ERR_OK) return rc;
    }
    return ERR_OK;
}

static int run_replay(ReplayConfig* replay,
                      bool use_ipc,
                      MessageBus* bus,
                      Transport* transport,
                      int duration) {
    if (!replay || !replay->enabled || !replay->bag_path) return ERR_OK;

    BagReader* reader = replay_open_reader(replay);
    if (!reader) {
        LOG_WARN("launcher",
                 "replay: cannot open bag '%s'%s", replay->bag_path,
                 replay->allow_legacy
                     ? ""
                     : " (strict: not a complete full-crc recording; "
                       "pass --replay-allow-legacy explicitly)");
        return ERR_IO;
    }

    char error[512] = {0};
    int rc = prepare_replay_nodes(replay, error, sizeof(error));
    if (rc != ERR_OK) {
        LOG_WARN("launcher", "replay setup failed: %s", error[0] ? error : err_str(rc));
        return rc;
    }

    rc = advertise_replay_topics(transport, reader,
                                 replay->selected_topics,
                                 replay->selected_topic_count);
    if (rc != ERR_OK) {
        LOG_WARN("launcher", "replay advertise failed: %s", err_str(rc));
        return rc;
    }

    ReplayPublishCtx publish_ctx = {
        .use_ipc = use_ipc,
        .bus = bus,
        .transport = transport,
    };
    ReplayStopCtx stop_ctx = {
        .use_deadline = duration > 0,
        .deadline_wall_us = duration > 0
            ? clock_now_monotonic_wall_us() + (uint64_t)duration * 1000000ULL
            : 0,
    };
    BagReplayOptions options;
    memset(&options, 0, sizeof(options));
    options.bus = use_ipc ? NULL : bus;
    options.publish_fn = replay_publish_cb;
    options.publish_user_data = &publish_ctx;
    options.speed = replay->speed;
    options.topic_filter = replay->topic_filter;
    options.start_offset_us = replay->start_offset_us;
    options.end_offset_us = replay->end_offset_us;
    options.loop = replay->loop;
    /* 单进程回放也不驱动 sim clock：被驱动的 clock_now_us() 返回注入的消息时间戳
     * 而非单调墙钟，会让依赖 clock_now_us() 做 usleep 排程的节点(如 monitor 的
     * 60Hz topology 导出)在回放期间只导出一帧 → 3D 停在首帧。而回放时所有计算节点
     * (flowsim/planning/control/...) 都被 bag 输出覆盖而跳过，没有任何节点需要被
     * 驱动的 sim clock —— 与 --multi 子进程保持墙钟一致。重放消息自带时间戳
     * (scene/frame.t_us 等)，消费者无需 sim clock。 */
    options.drive_sim_clock = false;
    options.should_stop = replay_stop_requested;
    options.should_stop_user_data = &stop_ctx;

    LOG_INFO("launcher",
             "replay start: bag=%s rate=%.3fx topic=%s loop=%s mode=%s integrity=%s",
             replay->bag_path, replay->speed,
             replay->topic_filter && replay->topic_filter[0] ? replay->topic_filter : "*",
             replay->loop ? "on" : "off",
             use_ipc ? "ipc" : "local",
             replay->allow_legacy ? "allow-legacy" : "strict");

    uint64_t played = 0;
    rc = bag_reader_play_with_options(reader, &options, &played);
    if (!use_ipc) clock_set_sim_mode(false);

    if (rc == ERR_OK) {
        LOG_INFO("launcher", "replay complete: %" PRIu64 " message(s)", played);
        usleep(200000);
    } else {
        LOG_WARN("launcher", "replay stopped: %s after %" PRIu64 " message(s)",
                 err_str(rc), played);
    }
    return rc;
}

static int parse_nonnegative_double(const char* text, double* out) {
    if (!text || !out) return ERR_INVALID_PARAM;
    char* end = NULL;
    double value = strtod(text, &end);
    if (end == text || (end && *end != '\0') || value < 0.0) return ERR_INVALID_PARAM;
    *out = value;
    return ERR_OK;
}

static int seconds_to_us(double seconds, uint64_t* out_us) {
    if (!out_us || seconds < 0.0) return ERR_INVALID_PARAM;
    double micros = seconds * 1000000.0;
    if (micros > (double)UINT64_MAX) return ERR_OVERFLOW;
    *out_us = (uint64_t)micros;
    return ERR_OK;
}

/* ── dlopen 单进程模式 ─────────────────────────────────────── */

/* 节点失败记账：必需失败与可选失败分开计数并点名。调用方在启动阶段
 * 结束后统一裁决，禁止「缺一个安全节点、其余起来照样 all running」。 */
typedef struct {
    int required_failed;
    int optional_failed;
    char required_names[512];
    char optional_names[512];
} StartLedger;

static void ledger_fail(StartLedger* led, NodeDesc* nd, const char* why) {
    /* failed 是吸收态：同一节点只记账一次。级联已记失败的节点关停时
     * 再楔死、被 SIGKILL 回收时 status 再异常，都只打日志不重复计数，
     * 否则摘要计数与名单重复（⑥ R3 架构席 G5）。 */
    if (nd->ledger_counted) {
        LOG_WARN("launcher", "node '%s' additional failure (already "
                 "counted): %s", nd->name, why);
        return;
    }
    nd->ledger_counted = true;
    char* names = nd->optional ? led->optional_names : led->required_names;
    size_t cap = nd->optional ? sizeof(led->optional_names)
                               : sizeof(led->required_names);
    if (names[0]) strncat(names, ", ", cap - strlen(names) - 1);
    strncat(names, nd->name, cap - strlen(names) - 1);
    if (nd->optional) {
        led->optional_failed++;
        LOG_WARN("launcher", "optional node '%s' failed: %s — continuing degraded",
                 nd->name, why);
    } else {
        led->required_failed++;
        LOG_ERROR("launcher", "required node '%s' failed: %s", nd->name, why);
    }
}

/* env 秒数解析：非法/越界显式 WARN 回缺省，不许 atoi 静默吞成 0 或
 * 超大值让关停升级名存实亡（⑥ R3 可靠性席 G3）。 */
static int env_seconds(const char* name, int def, int lo, int hi) {
    const char* env = getenv(name);
    if (!env || !env[0]) return def;
    char* end = NULL;
    long v = strtol(env, &end, 10);
    if (end == env || (end && *end != '\0') || v < lo || v > hi) {
        LOG_WARN("launcher", "%s='%s' invalid (want %d..%d) — using %ds",
                 name, env, lo, hi, def);
        return def;
    }
    return (int)v;
}

/* env 超时只在首次使用时解析并缓存：监护循环每 100ms 调 env_seconds
 * 时非法值会以 10 条/秒刷 WARN（⑥ R3 两席 G5/G3）。运行期改 env
 * 不再生效是刻意口径——超时契约在启动时定死，不中途漂移。 */
static int shutdown_timeout_sec(void) {
    static int cached = -1;
    if (cached < 0)
        cached = env_seconds("FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC", 5, 1, 60);
    return cached;
}
static int duration_grace_sec(void) {
    static int cached = -1;
    if (cached < 0)
        cached = env_seconds("FLOW_LAUNCHER_DURATION_GRACE_SEC", 5, 0, 60);
    return cached;
}
static int start_settle_sec_cached(void) {
    static int cached = -1;
    if (cached < 0)
        cached = env_seconds("FLOW_LAUNCHER_START_SETTLE_SEC", 10, 1, 120);
    return cached;
}

/* 监督降级标志（⑥ R5/R7）：容量/快照/subreaper/注入面任一环节
 * 无法保证全集监督时置位，退出契约非零收尾。定义提前到注入面
 * 之前：注入 token 拼写错误/超长截断同样置降级（R7 两席 G4，
 * 此前只 WARN 不生效，注入测试会假绿）。 */
static bool g_supervision_degraded = false;

#if !defined(_WIN32)
/* 监督降级故障注入（⑥ R6，可靠性席 G2：降级路径此前只有代码审查
 * 证据）。FLOW_LAUNCHER_TEST_INJECT 逗号分隔，取值：
 *   subreaper       prctl(PR_SET_CHILD_SUBREAPER) 模拟失败
 *   proc            /proc 模拟不可读
 *   snapshot-alloc  /proc 快照扩容模拟失败（截断）
 *   alloc           后代登记表扩容模拟失败
 *   group-unknown   进程组状态模拟 GROUP_UNKNOWN（拒绝整组信号）
 * 注入面刻意只朝 fail-closed 方向：每项都置监督降级并使退出非零，
 * 无法用它伪造成功；生产误设此 env 的后果是 launcher 非零退出并
 * 点名注入项，不会静默放行。未知 token / 空 token / 超长截断
 * 置监督降级非零（⑥ R7 两席 G4：拼写错误时证据静默不存在而
 * 测试照绿，与「误设必非零」口径差一格）。token 两侧空白容忍，空白=isspace 全集单源（⑥ R10 两席 G2：
 * 此前只认空格/tab，CRLF 带 \r 或纯 \r/\v/\f/\n 判 unknown
 * token 降级，与「纯空白与空 env 同口径」差一格）。 */
enum {
    INJECT_SUBREAPER = 1 << 0,
    INJECT_PROC = 1 << 1,
    INJECT_SNAPSHOT_ALLOC = 1 << 2,
    INJECT_ALLOC = 1 << 3,
    INJECT_GROUP_UNKNOWN = 1 << 4
};
static int test_inject_flags(void) {
    static int cached = -1;
    if (cached >= 0) return cached;
    cached = 0;
    const char* env = getenv("FLOW_LAUNCHER_TEST_INJECT");
    if (!env || !env[0]) return cached;
    /* 纯空白 env 与空 env 同口径（⑥ R9 架构席 G3）：两者都是
     * 「没写注入项」，脚本 FLOW_LAUNCHER_TEST_INJECT="$MAYBE"
     * 带空格不该非零。含逗号的空白段（" , "）仍是空 token
     * 降级，不在此放行。 */
    {
        const char* p = env;
        while (isspace((unsigned char)*p)) p++;
        if (!*p) return cached;
    }
    if (strlen(env) >= 256) {
        LOG_ERROR("launcher",
                  "FLOW_LAUNCHER_TEST_INJECT too long (%zu chars) — "
                  "refusing truncated parse, supervision degraded, "
                  "exit will be nonzero", strlen(env));
        g_supervision_degraded = true;
        return cached;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", env);
    /* 手写切分保留空段（⑥ R8 两席 G1）：strtok 折叠连续分隔符，
     * ","/",," 的空 token 根本不产生、静默退 0，与「空 token
     * 置降级」宣称差一格。逐段切分后空段走 unknown 分支降级；
     * 前导/尾随逗号同理。token 两侧空白容忍不变。 */
    for (char* seg = buf;;) {
        char* comma = strchr(seg, ',');
        if (comma) *comma = '\0';
        char* tok = seg;
        while (isspace((unsigned char)*tok)) tok++;
        char* tail = tok + strlen(tok);
        while (tail > tok && isspace((unsigned char)tail[-1]))
            *--tail = '\0';
        if (strcmp(tok, "subreaper") == 0) cached |= INJECT_SUBREAPER;
        else if (strcmp(tok, "proc") == 0) cached |= INJECT_PROC;
        else if (strcmp(tok, "snapshot-alloc") == 0)
            cached |= INJECT_SNAPSHOT_ALLOC;
        else if (strcmp(tok, "alloc") == 0) cached |= INJECT_ALLOC;
        else if (strcmp(tok, "group-unknown") == 0)
            cached |= INJECT_GROUP_UNKNOWN;
        else {
            LOG_ERROR("launcher",
                      "FLOW_LAUNCHER_TEST_INJECT token '%s' unknown "
                      "— supervision degraded, exit will be nonzero",
                      tok);
            g_supervision_degraded = true;
        }
        if (!comma) break;
        seg = comma + 1;
    }
    if (cached)
        LOG_WARN("launcher",
                 "FLOW_LAUNCHER_TEST_INJECT='%s' active — supervision "
                 "degradation is being injected, exit will be nonzero",
                 env);
    return cached;
}
static bool test_inject_enabled(int flag) {
    return (test_inject_flags() & flag) != 0;
}
#else
/* Windows 桩（⑥ R7 可靠性席 G3）：注入面是 POSIX 监督面，Windows
 * 恒 false；桩使任何守卫外调用点都能编译，不靠调用点恰好都在
 * !WIN32 块内这一巧合。 */
enum {
    INJECT_SUBREAPER = 1 << 0,
    INJECT_PROC = 1 << 1,
    INJECT_SNAPSHOT_ALLOC = 1 << 2,
    INJECT_ALLOC = 1 << 3,
    INJECT_GROUP_UNKNOWN = 1 << 4
};
static bool test_inject_enabled(int flag) { (void)flag; return false; }
#endif /* !_WIN32 */

#if !defined(_WIN32)
/* ── 后代进程监督（⑥ R4）─────────────────────────────────────
 * 进程组监督对 setsid() 脱组的孙进程结构性失效：组长干净退出后
 * 孙进程 ppid=1 存活、launcher 退 0（R3 可靠性席亲跑实锤）。
 * R4 三层收口（Linux）：
 *   1. launcher 设 PR_SET_CHILD_SUBREAPER，孤儿后代改挂 launcher
 *      而非 init，关停/归零时扫 ppid==launcher 的收养子进程；
 *   2. 运行期周期扫 /proc 记录组长后代（pid+starttime 双绑），
 *      组长死后对脱组后代逐个验身份发信号，不靠进程组；
 *   3. 残留进程组信号前验身份：组内出现 pid==pgid 且 starttime
 *      与原组长不符的活进程 = pgid 已被新组复用，禁止整组信号
 *      （R3 架构席 H2）；全僵尸成员不算残留（可靠性席 G4）。
 * 非 Linux POSIX 无 subreaper//proc，退回进程组监督并明说边界。 */

#if defined(__linux__)
typedef struct {
    pid_t    pid;
    pid_t    ppid;
    pid_t    pgrp;
    char     state;
    uint64_t starttime;
} ProcInfo;

/* 登记表与快照动态扩容，正常路径无固定上限；只有内存分配失败 /
 * /proc 不可读才降级（g_supervision_degraded 定义见注入面之前），
 * 且降级必须进退出码——不许容量满了还退 0 藏孤儿（R4 两席 H1）。 */
static bool g_descendant_abandoned = false;

static ProcInfo* g_proc_snapshot = NULL;
static int       g_proc_count = 0;
static int       g_proc_cap = 0;
static bool      g_proc_snapshot_truncated = false;
static uint64_t  g_proc_snapshot_us = 0;

/* 解析 /proc/<pid>/stat。comm 可含空格/括号，从最后一个 ')' 后
 * 按字段序读 state/ppid/pgrp/.../starttime（字段 3..22）。 */
static bool read_proc_info(pid_t pid, ProcInfo* out) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    FILE* f = fopen(path, "r");
    if (!f) return false;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) return false;
    buf[n] = '\0';
    char* rp = strrchr(buf, ')');
    if (!rp || rp[1] != ' ') return false;
    char* p = rp + 2;
    out->pid = pid;
    out->state = *p;
    /* state 后依次 ppid pgrp session tty tpgid flags minflt cminflt
     * majflt cmajflt utime stime cutime cstime priority nice
     * num_threads itrealvalue starttime —— 共 19 个数值字段。 */
    long long vals[19];
    for (int i = 0; i < 19; i++) {
        char* end = NULL;
        vals[i] = strtoll(p + 1, &end, 10);
        if (end == p + 1) return false;
        p = end;
    }
    out->ppid = (pid_t)vals[0];
    out->pgrp = (pid_t)vals[1];
    out->starttime = (uint64_t)vals[18];
    return true;
}

static int proc_info_cmp(const void* a, const void* b) {
    pid_t pa = ((const ProcInfo*)a)->pid;
    pid_t pb = ((const ProcInfo*)b)->pid;
    return (pa > pb) - (pa < pb);
}

static void refresh_proc_snapshot(bool force) {
    uint64_t now = clock_now_monotonic_wall_us();
    if (!force && g_proc_snapshot_us &&
        now - g_proc_snapshot_us < 20000ULL)
        return;
    if (test_inject_enabled(INJECT_SNAPSHOT_ALLOC)) {
        /* 注入：快照扩容失败 → 截断 + 降级，与真实 realloc 失败同路。 */
        if (!g_proc_snapshot_truncated)
            LOG_ERROR("launcher",
                      "proc snapshot allocation failed (injected) — "
                      "supervision degraded, exit will be nonzero");
        g_proc_snapshot_truncated = true;
        g_supervision_degraded = true;
        g_proc_count = 0;
        g_proc_snapshot_us = now;
        return;
    }
    DIR* d = test_inject_enabled(INJECT_PROC) ? NULL : opendir("/proc");
    if (!d) {
        /* /proc 不可读 = 监督面不可见：降级记账，不当全集为空。 */
        if (!g_proc_snapshot_truncated)
            LOG_ERROR("launcher",
                      "cannot open /proc (%s) — descendant supervision "
                      "degraded, exit will be nonzero", strerror(errno));
        g_proc_snapshot_truncated = true;
        g_supervision_degraded = true;
        g_proc_count = 0;
        g_proc_snapshot_us = now;
        return;
    }
    int count = 0;
    bool truncated = false;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        char* end = NULL;
        long pid = strtol(ent->d_name, &end, 10);
        if (end == ent->d_name || *end != '\0' || pid <= 0) continue;
        if (count >= g_proc_cap) {
            int new_cap = g_proc_cap ? g_proc_cap * 2 : 1024;
            ProcInfo* grown = realloc(g_proc_snapshot,
                                      (size_t)new_cap * sizeof(*grown));
            if (!grown) { truncated = true; break; }
            g_proc_snapshot = grown;
            g_proc_cap = new_cap;
        }
        if (read_proc_info((pid_t)pid, &g_proc_snapshot[count]))
            count++;
    }
    closedir(d);
    if (truncated && !g_proc_snapshot_truncated)
        LOG_ERROR("launcher",
                  "proc snapshot allocation failed at %d entries — "
                  "supervision degraded, exit will be nonzero", count);
    if (truncated) g_supervision_degraded = true;
    if (test_inject_enabled(INJECT_GROUP_UNKNOWN)) {
        /* 注入：组状态未知面。快照本身可读（登记/收养扫描照常），
         * 但组判定强制 UNKNOWN 且降级记账，验「拒绝整组信号」分支。 */
        static bool logged = false;
        if (!logged) {
            LOG_ERROR("launcher",
                      "process group state unknown (injected) — "
                      "supervision degraded, exit will be nonzero");
            logged = true;
        }
        truncated = true;
        g_supervision_degraded = true;
    }
    g_proc_snapshot_truncated = truncated;
    g_proc_count = count;
    g_proc_snapshot_us = now;
    /* 按 pid 排序供二分查找：归属上溯不再每层线性扫全快照
     * （R4 架构席 G1 全扫复杂度）。 */
    if (count > 1)
        qsort(g_proc_snapshot, (size_t)count, sizeof(ProcInfo),
              proc_info_cmp);
}

static const ProcInfo* find_proc(pid_t pid) {
    int lo = 0, hi = g_proc_count - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (g_proc_snapshot[mid].pid == pid) return &g_proc_snapshot[mid];
        if (g_proc_snapshot[mid].pid < pid) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}
#endif /* __linux__ */

/* 所有权契约（⑥ R6，架构席 G2）：launcher 直接 fork 的子进程只有
 * 节点组长（launch_node_process 是全文件唯一 fork 点，spawn 时在此
 * 显式登记 pid+starttime）。因此一切 ppid==launcher 的非组长进程
 * 按契约只能是节点派生后代（插件 fork / 孤儿收养），关停末扫对它
 * TERM→KILL 不是误杀而是契约执行。将来 launcher 若要派生合法
 * helper 子进程，必须经 launcher_register_exempt_child 登记豁免
 * （pid+starttime 双绑），未登记者一律按节点后代处理——豁免通道
 * 先于需求存在，杜绝「加了 helper 被末扫杀掉且无从声明」。 */
typedef struct {
    pid_t    pid;
    uint64_t starttime;
    bool     exempt;   /* 合法 helper 豁免（当前无使用者，通道预留） */
    bool     active;
} LauncherChild;
#define MAX_LAUNCHER_CHILDREN (MAX_NODES + 32)
static LauncherChild g_launcher_children[MAX_LAUNCHER_CHILDREN];

static bool register_launcher_child(pid_t pid, uint64_t starttime,
                                    bool exempt) {
    for (int i = 0; i < MAX_LAUNCHER_CHILDREN; i++) {
        LauncherChild* c = &g_launcher_children[i];
        if (c->active && c->pid == pid && c->starttime == starttime) {
            c->exempt = exempt;
            return true;
        }
        if (!c->active) {
            c->pid = pid;
            c->starttime = starttime;
            c->exempt = exempt;
            c->active = true;
            return true;
        }
    }
    LOG_ERROR("launcher",
              "launcher child registry full (%d) — ownership of pid=%d "
              "unrecorded, supervision degraded",
              MAX_LAUNCHER_CHILDREN, (int)pid);
    return false;
}

/* 豁免登记通道：launcher 自有 helper spawn 后立即调用。当前无
 * 调用方（launcher 只 fork 节点组长），保留为显式契约面。 */
#if defined(__GNUC__)
__attribute__((unused))
#endif
static bool launcher_register_exempt_child(pid_t pid,
                                           uint64_t starttime) {
    /* starttime=0 不登记：通配豁免对 pid 复用者永久成立（⑥ R7
     * 两席 G2）。身份读不到就置降级，不发通配通行证。 */
    if (!starttime) {
        LOG_ERROR("launcher",
                  "exempt child pid=%d registered without starttime "
                  "— refusing wildcard exemption, supervision "
                  "degraded", (int)pid);
        g_supervision_degraded = true;
        return false;
    }
    return register_launcher_child(pid, starttime, true);
}

/* 组长回收时失效所有权登记：条目永不失效时组长 pid 被后代复用，
 * 该后代在 record/adopted/signal 四面全被当组长跳过、孤儿逃逸
 * 且可退 0（⑥ R7 两席 G2）。 */
static void unregister_launcher_child(pid_t pid, uint64_t starttime) {
    for (int i = 0; i < MAX_LAUNCHER_CHILDREN; i++) {
        LauncherChild* c = &g_launcher_children[i];
        if (c->active && !c->exempt && c->pid == pid &&
            c->starttime == starttime)
            c->active = false;
    }
}

static bool is_exempt_child(pid_t pid, uint64_t starttime) {
    for (int i = 0; i < MAX_LAUNCHER_CHILDREN; i++) {
        const LauncherChild* c = &g_launcher_children[i];
        if (c->active && c->exempt && c->pid == pid &&
            c->starttime && starttime && c->starttime == starttime)
            return true;
    }
    return false;
}

static bool is_node_leader_pid(pid_t pid, uint64_t starttime) {
    /* 身份双绑（⑥ R7 两席 G2）：登记表与节点表都比 pid+starttime，
     * 组长死后 pid 被后代复用不再冒充组长逃逸监督。starttime=0
     * （spawn 时 /proc 读不到）只在组长未回收时 pid 单绑——未回收
     * 进程的 pid 不会被复用（僵尸仍占 pid），回收后单绑自动失效；
     * 该形态 spawn 时已置监督降级。登记表条目在 reap 时失效，
     * 节点表靠 reaped 标志同口径。复杂度有界：登记表 ≤64、节点
     * ≤32 均为常数上限，不随进程数增长（架构席 G3 剩余面）。 */
    for (int i = 0; i < MAX_LAUNCHER_CHILDREN; i++) {
        const LauncherChild* c = &g_launcher_children[i];
        if (c->active && !c->exempt && c->pid == pid &&
            c->starttime && starttime && c->starttime == starttime)
            return true;
    }
    for (int i = 0; i < g_node_count; i++) {
        NodeDesc* nd = &g_nodes[i];
        if (nd->pid != pid) continue;
        if (nd->leader_starttime && starttime &&
            nd->leader_starttime == starttime)
            return true;
        if (!nd->leader_starttime && !nd->reaped) return true;
        /* 候选 starttime=0（快照该 pid 解析失败）而组长未回收
         * （⑥ R8 可靠性席 G3）：未回收进程 pid 不会被复用，
         * pid 命中即组长本人——此前判非组长，活组长被登记成
         * 未登记直系后代。身份读不到与 spawn 侧同口径置监督
         * 降级，不默认非组长去信号它。 */
        if (!starttime && !nd->reaped) {
            /* 置降级须点名（⑥ R9 架构席 G4）：此前无日志，
             * /proc 一次解析失败整轮非零收尾却找不到原因。
             * 本函数在扫描中高频调用，每节点只点名一次防刷屏
             * （⑥ R10 两席 G3：此前进程级 static 只报第一个
             * 节点，第二个身份读不到降级无点名；节点 ≤32 有界）。 */
            if (!nd->leader_identity_warned) {
                nd->leader_identity_warned = true;
                LOG_WARN("launcher",
                         "node '%s' leader pid=%d identity "
                         "(starttime) unreadable — supervision "
                         "degraded, exit will be nonzero",
                         nd->name, (int)pid);
            }
            g_supervision_degraded = true;
            return true;
        }
    }
    return false;
}

#if defined(__linux__)
typedef struct {
    pid_t    pid;
    uint64_t starttime;
    int      node_idx;      /* -1 = 收养孤儿，归属节点未知 */
    uint64_t term_sent_us;
    bool     kill_sent;
    bool     active;
} TrackedDescendant;
/* 动态扩容（初值 256）：固定上限满时静默漏管是 R4 两席 H1，
 * 257 个 setsid 孙进程服从 SIGTERM 也收不到信号可退 0 留孤儿。
 * 扩容失败置 g_supervision_degraded 非零收尾，且关停期直扫
 * ppid==launcher 的收养子进程逐个信号，不依赖登记表兜底。 */
static TrackedDescendant* g_descendants = NULL;
static int g_descendant_cap = 0;
static bool g_orphan_sigkill_unattributed = false;
static uint64_t g_last_descendant_scan_us = 0;

/* pid 哈希索引（⑥ R6，架构席 G3 监督复杂度）：此前 track_descendant
 * 与归属继承、adopted_untracked 判定都是对登记表线性扫，容量
 * fail-closed 把漏管换成上万后代时 O(进程数×登记数) 吃满 CPU。
 * 现在 pid→槽位开放寻址哈希（存槽位下标+1，0=空），track/继承/
 * untracked 判定摊还 O(1)；槽位失效后哈希条目变陈旧，查找时验
 * active+pid+starttime 跳过，装载率过高时按 active 集重建。
 * 哈希分配失败降级为线性扫（正确性不变）并置监督降级非零——
 * 性能面失败也不静默。/proc 全扫本身 O(全进程) 是监督的固有
 * 成本，200ms 节流 + 快照 20ms 缓存已封顶频率。 */
static int* g_descendant_hash = NULL;
static int  g_descendant_hash_cap = 0;   /* 2 的幂 */
static int  g_descendant_hash_used = 0;
static int  g_descendant_free_hint = 0;

static unsigned descendant_hash_of(pid_t pid) {
    unsigned x = (unsigned)pid * 2654435761u;
    return x >> 16;
}

static void descendant_hash_rebuild(void) {
    int want = 1024;
    while (want < g_descendant_cap * 4) want *= 2;
    int* table = calloc((size_t)want, sizeof(int));
    if (!table) {
        free(g_descendant_hash);
        g_descendant_hash = NULL;
        g_descendant_hash_cap = 0;
        g_descendant_hash_used = 0;
        if (!g_supervision_degraded)
            LOG_ERROR("launcher",
                      "descendant hash allocation failed — supervision "
                      "degraded (linear fallback), exit will be nonzero");
        g_supervision_degraded = true;
        return;
    }
    free(g_descendant_hash);
    g_descendant_hash = table;
    g_descendant_hash_cap = want;
    g_descendant_hash_used = 0;
    for (int i = 0; i < g_descendant_cap; i++) {
        if (!g_descendants[i].active) continue;
        unsigned h = descendant_hash_of(g_descendants[i].pid) &
                     (unsigned)(want - 1);
        while (table[h]) h = (h + 1) & (unsigned)(want - 1);
        table[h] = i + 1;
        g_descendant_hash_used++;
    }
}

static void descendant_hash_insert(int slot_idx) {
    if (!g_descendant_hash) return;
    if (g_descendant_hash_used * 10 > g_descendant_hash_cap * 7) {
        descendant_hash_rebuild();
        if (!g_descendant_hash) return;
    }
    unsigned mask = (unsigned)(g_descendant_hash_cap - 1);
    unsigned h = descendant_hash_of(g_descendants[slot_idx].pid) & mask;
    while (g_descendant_hash[h]) {
        if (g_descendant_hash[h] == slot_idx + 1) return;
        h = (h + 1) & mask;
    }
    g_descendant_hash[h] = slot_idx + 1;
    g_descendant_hash_used++;
}

/* 按 pid 查登记槽位。exact_start 时 starttime 必须相等（身份核对），
 * 否则任一 active 同 pid 槽位即可（归属继承）。无哈希时线性兜底。 */
static TrackedDescendant* descendant_find(pid_t pid, uint64_t starttime,
                                          bool exact_start) {
    if (g_descendant_hash) {
        unsigned mask = (unsigned)(g_descendant_hash_cap - 1);
        unsigned h = descendant_hash_of(pid) & mask;
        while (g_descendant_hash[h]) {
            TrackedDescendant* td =
                &g_descendants[g_descendant_hash[h] - 1];
            if (td->active && td->pid == pid &&
                (!exact_start || td->starttime == starttime))
                return td;
            h = (h + 1) & mask;
        }
        return NULL;
    }
    for (int i = 0; i < g_descendant_cap; i++) {
        TrackedDescendant* td = &g_descendants[i];
        if (td->active && td->pid == pid &&
            (!exact_start || td->starttime == starttime))
            return td;
    }
    return NULL;
}

static void track_descendant(pid_t pid, uint64_t starttime, int node_idx) {
    if (pid <= 0 || pid == getpid() || is_node_leader_pid(pid, starttime)) return;
    if (is_exempt_child(pid, starttime)) return;
    TrackedDescendant* existing = descendant_find(pid, starttime, true);
    if (existing) {
        if (existing->node_idx < 0 && node_idx >= 0)
            existing->node_idx = node_idx;
        return;
    }
    TrackedDescendant* slot = NULL;
    for (int n = 0; n < g_descendant_cap; n++) {
        int i = (g_descendant_free_hint + n) % g_descendant_cap;
        if (!g_descendants[i].active) {
            slot = &g_descendants[i];
            g_descendant_free_hint = i + 1;
            break;
        }
    }
    if (!slot) {
        int new_cap = g_descendant_cap ? g_descendant_cap * 2 : 256;
        TrackedDescendant* grown = test_inject_enabled(INJECT_ALLOC)
            ? NULL
            : realloc(g_descendants,
                      (size_t)new_cap * sizeof(*grown));
        if (!grown) {
            if (!g_supervision_degraded)
                LOG_ERROR("launcher",
                          "descendant tracking allocation failed%s "
                          "(cap=%d) — supervision degraded, exit "
                          "will be nonzero",
                          test_inject_enabled(INJECT_ALLOC)
                              ? " (injected)" : "",
                          g_descendant_cap);
            g_supervision_degraded = true;
            return;
        }
        memset(grown + g_descendant_cap, 0,
               (size_t)(new_cap - g_descendant_cap) * sizeof(*grown));
        slot = &grown[g_descendant_cap];
        g_descendants = grown;
        g_descendant_cap = new_cap;
        descendant_hash_rebuild();  /* 槽位下标不变，哈希按新容量重建 */
    }
    slot->pid = pid;
    slot->starttime = starttime;
    slot->node_idx = node_idx;
    slot->term_sent_us = 0;
    slot->kill_sent = false;
    slot->active = true;
    descendant_hash_insert((int)(slot - g_descendants));
}

/* 后代是否仍活着且身份未变。pid 复用（starttime 不符）/已死/
 * 僵尸都算不活；收养的僵尸顺手 waitpid 回收，不留僵尸占位。 */
static bool tracked_descendant_alive(TrackedDescendant* td) {
    if (!td->active) return false;
    ProcInfo info;
    if (!read_proc_info(td->pid, &info) ||
        info.starttime != td->starttime) {
        td->active = false;
        return false;
    }
    if (info.state == 'Z') {
        if (info.ppid == getpid()) {
            int status;
            (void)waitpid(td->pid, &status, WNOHANG);
        }
        td->active = false;
        return false;
    }
    return true;
}

/* 周期扫 /proc：记录组长后代与收养孤儿。节流 200ms，force 时
 * 立即扫（组长回收/关停裁决前）。归属判定沿 ppid 链上溯到
 * 组长或已登记后代；ppid==launcher 的非组长即收养孤儿。 */
static void record_descendants(bool force) {
    uint64_t now = clock_now_monotonic_wall_us();
    if (!force && g_last_descendant_scan_us &&
        now - g_last_descendant_scan_us < 200000ULL)
        return;
    g_last_descendant_scan_us = now;
    /* 先清已死登记，防长跑 transient fork 填满登记表。 */
    for (int i = 0; i < g_descendant_cap; i++)
        if (g_descendants[i].active)
            (void)tracked_descendant_alive(&g_descendants[i]);
    refresh_proc_snapshot(force);
    for (int i = 0; i < g_proc_count; i++) {
        const ProcInfo* pi = &g_proc_snapshot[i];
        if (pi->pid == getpid() || pi->state == 'Z') continue;
        if (is_node_leader_pid(pi->pid, pi->starttime)) continue;
        if (pi->ppid == getpid()) {
            if (is_exempt_child(pi->pid, pi->starttime)) continue;
            /* 所有权契约：未登记的直系子进程只能是节点派生后代，
             * 首次发现点名（登记表已有则不重复刷）。 */
            if (!descendant_find(pi->pid, pi->starttime, true))
                LOG_WARN("launcher",
                         "unregistered direct child pid=%d — per "
                         "ownership contract treating as node-derived "
                         "descendant (launcher spawns only node "
                         "leaders; helpers must register exempt)",
                         (int)pi->pid);
            track_descendant(pi->pid, pi->starttime, -1);
            continue;
        }
        pid_t cur = pi->ppid;
        /* ppid 链在 launcher 处截止：越过 launcher 爬祖先会把
         * launcher 自己的兄弟进程误认成节点后代（R4 架构席 H2）。 */
        for (int depth = 0; depth < 32 && cur > 1 &&
                            cur != getpid(); depth++) {
            int leader_idx = -1;
            for (int j = 0; j < g_node_count; j++) {
                if (g_nodes[j].pid == cur && !g_nodes[j].reaped) {
                    /* 组长 pid 被复用时 starttime 对不上，不认亲 */
                    const ProcInfo* lp = find_proc(cur);
                    if (!g_nodes[j].leader_starttime || !lp ||
                        lp->starttime == g_nodes[j].leader_starttime)
                        leader_idx = j;
                    break;
                }
            }
            if (leader_idx >= 0) {
                track_descendant(pi->pid, pi->starttime, leader_idx);
                break;
            }
            /* 归属未知（-1）的收养后代同样继承：A 被收养、A 的
             * 子进程 B 此前不继承登记，A 被 SIGKILL 后 B 才成孤儿
             * 且末扫只观测不信号（R4 架构席 H2）。哈希 O(1) 查找
             * 替代对登记表线性扫（R6 架构席 G3）。 */
            TrackedDescendant* parent_td =
                descendant_find(cur, 0, false);
            if (parent_td) {
                track_descendant(pi->pid, pi->starttime,
                                 parent_td->node_idx);
                break;
            }
            const ProcInfo* parent = find_proc(cur);
            if (!parent) break;
            cur = parent->ppid;
        }
    }
}

/* 回收收养僵尸（ppid==launcher 的非组长僵尸）。只 waitpid 具体
 * pid，绝不 waitpid(-1) 偷组长 status。 */
static void reap_adopted_zombies(void) {
    refresh_proc_snapshot(false);  /* 20ms 缓存够用，不每轮全扫 */
    for (int i = 0; i < g_proc_count; i++) {
        const ProcInfo* pi = &g_proc_snapshot[i];
        if (pi->ppid == getpid() && pi->state == 'Z' &&
            !is_node_leader_pid(pi->pid, pi->starttime)) {
            int status;
            (void)waitpid(pi->pid, &status, WNOHANG);
        }
    }
    for (int i = 0; i < g_descendant_cap; i++)
        if (g_descendants[i].active)
            (void)tracked_descendant_alive(&g_descendants[i]);
}

/* 孤儿判定：归属组长已回收，或收养归属未知。组长还活着的后代
 * 不在运行期信号（节点自有 helper），关停时全信号。 */
static bool descendant_is_orphaned(const TrackedDescendant* td) {
    if (td->node_idx < 0) return true;
    return g_nodes[td->node_idx].reaped;
}

/* 对登记后代逐个验身份（pid+starttime）发信号。
 * node_idx: >=0 只该节点，-1 只收养未知，-2 全部。
 * only_orphaned: 只信号孤儿（运行期）；关停时传 false 全信号。
 * 返回实际信号数。 */
static int signal_tracked_descendants(int node_idx, int sig,
                                      bool only_orphaned) {
    int signalled = 0;
    uint64_t now = clock_now_monotonic_wall_us();
    for (int i = 0; i < g_descendant_cap; i++) {
        TrackedDescendant* td = &g_descendants[i];
        if (!td->active) continue;
        if (node_idx != -2 && td->node_idx != node_idx) continue;
        if (only_orphaned && !descendant_is_orphaned(td)) continue;
        if (!tracked_descendant_alive(td)) continue;
        if (kill(td->pid, sig) != 0 && errno == ESRCH) {
            td->active = false;
            continue;
        }
        signalled++;
        if (sig == SIGTERM && !td->term_sent_us) {
            td->term_sent_us = now;
            LOG_WARN("launcher",
                     "signalling %s descendant pid=%d (node '%s') — "
                     "derived processes must not outlive their node",
                     td->node_idx >= 0 ? "orphaned" : "adopted orphan",
                     (int)td->pid,
                     td->node_idx >= 0 ? g_nodes[td->node_idx].name
                                       : "<adopted>");
        }
        if (sig == SIGKILL) {
            td->kill_sent = true;
            if (td->node_idx < 0) g_orphan_sigkill_unattributed = true;
        }
    }
    return signalled;
}

static bool tracked_descendants_live(int node_idx, bool only_orphaned) {
    for (int i = 0; i < g_descendant_cap; i++) {
        TrackedDescendant* td = &g_descendants[i];
        if (!td->active) continue;
        if (node_idx != -2 && td->node_idx != node_idx) continue;
        if (only_orphaned && !descendant_is_orphaned(td)) continue;
        if (tracked_descendant_alive(td)) return true;
    }
    return false;
}

/* 直扫收养子进程（ppid==launcher 的非组长活进程）：不依赖登记表，
 * 登记扩容失败/临终 fork 未及登记时关停闭环靠它兜底逐个信号。
 * dlopen 模式插件直接 fork 的子进程也走此面（ppid 本就是
 * launcher），stop/cleanup 后仍存活即孤儿。 */
/* 用当前快照判定（调用方先 record/refresh），不在判定里全扫。 */
static bool adopted_children_live(void) {
    for (int i = 0; i < g_proc_count; i++) {
        const ProcInfo* pi = &g_proc_snapshot[i];
        if (pi->ppid == getpid() && pi->state != 'Z' &&
            !is_node_leader_pid(pi->pid, pi->starttime) &&
            !is_exempt_child(pi->pid, pi->starttime))
            return true;
    }
    return false;
}

static int signal_adopted_children(int sig) {
    refresh_proc_snapshot(true);
    /* 先抄 pid+starttime 再逐个复核身份信号，防快照后 pid 复用。 */
    int signalled = 0;
    int n = g_proc_count;
    pid_t* pids = malloc((size_t)(n > 0 ? n : 1) * sizeof(*pids));
    uint64_t* starts = malloc((size_t)(n > 0 ? n : 1) * sizeof(*starts));
    if (!pids || !starts) {
        free(pids); free(starts);
        g_supervision_degraded = true;
        return 0;
    }
    int m = 0;
    for (int i = 0; i < n; i++) {
        const ProcInfo* pi = &g_proc_snapshot[i];
        if (pi->ppid == getpid() && pi->state != 'Z' &&
            !is_node_leader_pid(pi->pid, pi->starttime) &&
            !is_exempt_child(pi->pid, pi->starttime)) {
            pids[m] = pi->pid;
            starts[m] = pi->starttime;
            m++;
        }
    }
    for (int i = 0; i < m; i++) {
        ProcInfo info;
        if (!read_proc_info(pids[i], &info) ||
            info.starttime != starts[i] || info.ppid != getpid() ||
            info.state == 'Z')
            continue;
        if (kill(pids[i], sig) == 0) signalled++;
    }
    free(pids); free(starts);
    return signalled;
}

/* 收养子进程中未登记的（临终 fork 未及登记/扩容失败）：关停
 * 闭环以此识别 newcomer 并给它完整的 TERM 宽限。 */
static bool adopted_untracked_live(void) {
    for (int i = 0; i < g_proc_count; i++) {
        const ProcInfo* pi = &g_proc_snapshot[i];
        if (pi->ppid != getpid() || pi->state == 'Z' ||
            is_node_leader_pid(pi->pid, pi->starttime) ||
            is_exempt_child(pi->pid, pi->starttime))
            continue;
        if (!descendant_find(pi->pid, pi->starttime, true))
            return true;
    }
    return false;
}

/* subreaper 设置（multi/dlopen 共用）：孤儿后代改挂 launcher 而非
 * init，关停时扫得到。Linux 设置失败 = 监督保证降级，置标志
 * 非零收尾，不假装保证（R4 架构席 G3 降级不进退出契约）。 */
static void ensure_subreaper(const char* mode) {
    if (test_inject_enabled(INJECT_SUBREAPER)) {
        LOG_ERROR("launcher",
                  "PR_SET_CHILD_SUBREAPER failed (injected) in %s "
                  "mode — setsid grandchildren may escape adoption "
                  "scan; supervision degraded, exit will be nonzero",
                  mode);
        g_supervision_degraded = true;
        return;
    }
    if (prctl(PR_SET_CHILD_SUBREAPER, 1) != 0) {
        LOG_ERROR("launcher",
                  "PR_SET_CHILD_SUBREAPER failed (%s) in %s mode — "
                  "setsid grandchildren may escape adoption scan; "
                  "supervision degraded, exit will be nonzero",
                  strerror(errno), mode);
        g_supervision_degraded = true;
    }
}

/* 孤儿后代 SIGTERM 超时升级 SIGKILL（逐个验身份）。归属节点的
 * 记账到该节点（必需节点使 launcher 非零）；收养未知归属的
 * 置 unattributed 标志，调用方同样非零收尾，不许退 0 藏孤儿。 */
static void escalate_orphaned_descendants(StartLedger* led,
                                          int shutdown_sec) {
    uint64_t now = clock_now_monotonic_wall_us();
    for (int i = 0; i < g_descendant_cap; i++) {
        TrackedDescendant* td = &g_descendants[i];
        if (!td->active || td->kill_sent || !td->term_sent_us) continue;
        if (!descendant_is_orphaned(td)) continue;
        if (now - td->term_sent_us <
            (uint64_t)shutdown_sec * 1000000ULL)
            continue;
        if (!tracked_descendant_alive(td)) continue;
        if (td->node_idx >= 0) {
            NodeDesc* nd = &g_nodes[td->node_idx];
            char why[192];
            snprintf(why, sizeof(why),
                     "descendant pid=%d remained %ds after leader "
                     "exit (ignored SIGTERM) — SIGKILL",
                     (int)td->pid, shutdown_sec);
            nd->failed = true;
            ledger_fail(led, nd, why);
        } else {
            LOG_ERROR("launcher",
                      "adopted orphan pid=%d ignored SIGTERM for %ds "
                      "— SIGKILL", (int)td->pid, shutdown_sec);
            g_orphan_sigkill_unattributed = true;
        }
        kill(td->pid, SIGKILL);
        td->kill_sent = true;
    }
}
#else
/* 非 Linux POSIX：无 subreaper//proc，后代监督退回进程组，
 * 保证边界按平台分档明说（multi/dlopen 均然）。 */
static bool g_descendant_abandoned = false;
static bool g_proc_snapshot_truncated = false;
static void record_descendants(bool force) { (void)force; }
static bool adopted_children_live(void) { return false; }
static int signal_adopted_children(int sig) { (void)sig; return 0; }
static bool adopted_untracked_live(void) { return false; }
static void ensure_subreaper(const char* mode) {
    LOG_WARN("launcher",
             "descendant supervision is process-group only on this "
             "platform (%s mode): setsid grandchildren are not "
             "reaped by the launcher", mode);
}
static void reap_adopted_zombies(void) {}
static int signal_tracked_descendants(int node_idx, int sig,
                                      bool only_orphaned) {
    (void)node_idx; (void)sig; (void)only_orphaned;
    return 0;
}
static bool tracked_descendants_live(int node_idx, bool only_orphaned) {
    (void)node_idx; (void)only_orphaned;
    return false;
}
static void escalate_orphaned_descendants(StartLedger* led,
                                          int shutdown_sec) {
    (void)led; (void)shutdown_sec;
}
static bool g_orphan_sigkill_unattributed = false;
/* 末扫闭环在非 Linux 上只剩进程组面：登记表恒空，桩类型/全局
 * 使 sweep 同一份代码可编译（此前 sweep 直接引用 Linux 专有
 * g_descendant_cap，非 Linux POSIX 构建实际是坏的）。 */
typedef struct {
    pid_t    pid;
    uint64_t starttime;
    int      node_idx;
    uint64_t term_sent_us;
    bool     kill_sent;
    bool     active;
} TrackedDescendant;
static TrackedDescendant* g_descendants = NULL;
static int g_descendant_cap = 0;
static bool tracked_descendant_alive(TrackedDescendant* td) {
    (void)td;
    return false;
}
#endif /* __linux__ */

/* 残留进程组状态。GROUP_REUSED = pgid 已被新进程组复用（组内
 * 活进程 pid==pgid 但 starttime 与原组长不符），整组信号会误杀
 * 无辜新组，禁止（⑥ R3 架构席 H2）。全僵尸成员 = GROUP_GONE，
 * 不吃关停超时、不记假失败（可靠性席 G4）。
 * 残余理论窗口：复用组组长也在孤儿窗口内先死、只剩其成员时
 * 身份判据看不见新组长；登记后代逐个 pid+starttime 验身份
 * 不受此窗口影响，整组信号只是未登记成员的兜底。 */
/* GROUP_UNKNOWN：快照截断（分配失败//proc 不可读）时组内成员
 * 可能落在快照外——未知不许当消失（R4 架构席 H1），但身份未
 * 核实也不许整组信号（防 pgid 复用误杀），只逐个信号登记/
 * 收养后代并降级非零收尾。 */
typedef enum { GROUP_GONE = 0, GROUP_LIVE, GROUP_REUSED,
               GROUP_UNKNOWN } GroupState;

static GroupState node_group_state(NodeDesc* nd, bool force_scan) {
    if (nd->pid <= 0) return GROUP_GONE;
    if (test_inject_enabled(INJECT_GROUP_UNKNOWN)) {
        (void)force_scan;
        return GROUP_UNKNOWN;  /* 注入：验拒绝整组信号分支 */
    }
#if defined(__linux__)
    refresh_proc_snapshot(force_scan);
    int live = 0;
    for (int i = 0; i < g_proc_count; i++) {
        const ProcInfo* pi = &g_proc_snapshot[i];
        if (pi->pgrp != nd->pid || pi->state == 'Z') continue;
        if (pi->pid == nd->pid && nd->leader_starttime &&
            pi->starttime != nd->leader_starttime)
            return GROUP_REUSED;
        live++;
    }
    if (live > 0) return GROUP_LIVE;
    return g_proc_snapshot_truncated ? GROUP_UNKNOWN : GROUP_GONE;
#else
    (void)force_scan;
    return (kill(-nd->pid, 0) == 0 || errno == EPERM)
               ? GROUP_LIVE : GROUP_GONE;
#endif
}

static bool node_group_exists(NodeDesc* nd) {
    GroupState st = node_group_state(nd, false);
    return st == GROUP_LIVE || st == GROUP_UNKNOWN;
}

/* 整组发信号（孙进程一并关停）。信号前验组身份：pgid 复用时
 * 只在组长未回收且身份相符时退回单 pid，绝不整组误杀。 */
static void kill_node_group(NodeDesc* nd, int sig) {
    GroupState st = node_group_state(nd, sig == SIGKILL);
    if (st == GROUP_LIVE) {
        if (kill(-nd->pid, sig) == 0) return;
        if (errno != ESRCH) return;
    } else if (st == GROUP_REUSED) {
        LOG_WARN("launcher",
                 "node '%s' pgid=%d reused by a new process group — "
                 "refusing group signal %d", nd->name, (int)nd->pid, sig);
        return;
    } else if (st == GROUP_UNKNOWN) {
        LOG_WARN("launcher",
                 "node '%s' pgid=%d group state unknown (snapshot "
                 "truncated) — refusing unverified group signal %d",
                 nd->name, (int)nd->pid, sig);
        if (!nd->reaped) kill(nd->pid, sig);
        return;
    }
    if (!nd->reaped) kill(nd->pid, sig);
}
#endif

/* 首个已失败的依赖名（无则 NULL）。拓扑序保证依赖先于依赖者裁决，
 * start/spawn 阶段逐节点复查，堵「可选依赖 start 失败、必需依赖者
 * 照常启动」的残缺 pipeline（⑥ R2 两席实锤）。 */
static const char* failed_dependency(const NodeDesc* nd) {
    for (int d = 0; d < nd->depends_count; d++) {
        int dep = find_node_index(nd->depends[d]);
        if (dep >= 0 && g_nodes[dep].failed) return nd->depends[d];
    }
    return NULL;
}

static int count_started_nodes(void) {
    int n = 0;
    for (int i = 0; i < g_node_count; i++)
        if (g_nodes[i].started && !g_nodes[i].failed) n++;
    return n;
}

#if !defined(_WIN32)
static int close_descendant_sweep(StartLedger* led, int timeout_sec);
#endif

static int run_dlopen_mode(int duration, int stagger_ms,
                           MessageBus* bus, Transport* transport,
                           DiscoveryManager* discovery, Scheduler* scheduler,
                           ReplayConfig* replay) {

    LOG_INFO("launcher", "mode: dlopen (single-process)");

    /* 启动成败契约（⑥ 第一刀）：必需节点（缺省全部）任一
     * dlopen/校验/init/start 失败，launcher 非零退出并点名，且不启动
     * 残缺 pipeline。可选节点须配置显式 "optional": true，失败只降级
     * 并在摘要点名。此前只在「全部失败」时才非零退出，缺一个安全
     * 节点照样打 all nodes running 退 0；全部节点无 library 时甚至
     * 睡满 duration 退 0。 */
    StartLedger led = {0};
    int attempted = 0;
    int loaded = 0;
    bool interrupted = false;
#if !defined(_WIN32)
    /* dlopen 边界（⑥ R5）：插件同进程运行，fork 的 setsid 孙进程
     * 此前 launcher 干净退 0 留孤儿（R4 可靠性席 G1 亲跑实锤）。
     * 与 multi 同口径设 subreaper 收养孤儿后代，运行期周期登记，
     * stop/cleanup 后残留后代走关停末扫闭环 TERM→KILL 记账；
     * 合法 helper 须由节点 stop 时自清，残留即孤儿。 */
    ensure_subreaper("dlopen");
    (void)shutdown_timeout_sec();
#endif

    /* 初始化所有节点插件。契约边界明说：dlopen 模式 init/start/stop/
     * cleanup 是同进程同步调用，节点在这些钩子里楔死宿主无看门狗
     * （multi 模式靠进程组 SIGKILL 升级兜底）；钩子必须限时返回。 */
    for (int i = 0; i < g_node_count; i++) {
        if (!g_running) { interrupted = true; break; }
        NodeDesc* nd = &g_nodes[i];
        if (nd->replay_disabled) {
            node_lifecycle_transition(nd, LC_REPLAY_DISABLED, "replay");
            LOG_INFO("launcher", "[%d/%d] skipped %-16s  (replay-supplied source)",
                     i + 1, g_node_count, nd->name);
            continue;
        }
        if (!nd->auto_start) {
            node_lifecycle_transition(nd, LC_PARKED, "auto_start=false");
            LOG_INFO("launcher", "[%d/%d] skipped %-16s  (auto_start=false)",
                     i + 1, g_node_count, nd->name);
            continue;
        }
        if (!nd->library[0]) {
            nd->failed = true;
            ledger_fail(&led, nd, "no library_path configured");
            continue;
        }

        /* 尝试加载 .so — 支持绝对路径、相对路径和库名三种格式 */
        /* RTLD_GLOBAL: 把 .so 的符号暴露给后续加载的库 (依赖传递) */
        /* RTLD_LAZY:   推迟解析, 让 .so 能从主进程继承 net_transport* 等符号 */
        attempted++;
        int dlflags = RTLD_LAZY | RTLD_GLOBAL;
        /* dlopen 构造器/dlsym/node_get_plugin 同样可楔死，看门狗
         * 覆盖整个加载段（⑥ R7），validate 后 disarm。 */
        HookWatchdog load_wd;
        hook_watchdog_arm(&load_wd, nd->name, "dlopen/get_plugin");
        nd->lib_handle = dlopen(nd->library, dlflags);
        const char* strict_lib = getenv("FLOW_LAUNCHER_STRICT_LIBRARY");
        bool strict_library = strict_lib && strcmp(strict_lib, "1") == 0;
        if (!nd->lib_handle && !strict_library) {
            /* 回退1: build/lib/<libname>。回退命中必须明示实际加载的
             * 路径；FLOW_LAUNCHER_STRICT_LIBRARY=1 时拒绝回退换库，
             * 防必需安全节点跑另一构建的陈旧 .so 还退 0。 */
            char alt[512];
            const char* basename = strrchr(nd->library, '/');
#if defined(_WIN32)
            const char* bslash = strrchr(nd->library, '\\');
            if (!basename || (bslash && bslash > basename)) basename = bslash;
#endif
            basename = basename ? basename + 1 : nd->library;
            snprintf(alt, sizeof(alt), "build/lib/%s", basename);
            nd->lib_handle = dlopen(alt, dlflags);
            if (nd->lib_handle)
                LOG_WARN("launcher",
                         "node '%s': configured library '%s' failed to load; "
                         "loaded FALLBACK '%s' instead — verify this is the "
                         "intended build", nd->name, nd->library, alt);
        }
#if defined(_WIN32)
        if (!nd->lib_handle && !strict_library) {
            char dll_name[256];
            const char* basename = strrchr(nd->library, '/');
            const char* bslash = strrchr(nd->library, '\\');
            if (!basename || (bslash && bslash > basename)) basename = bslash;
            basename = basename ? basename + 1 : nd->library;
            snprintf(dll_name, sizeof(dll_name), "%s", basename);
            size_t n = strlen(dll_name);
            if (n > 3 && strcmp(dll_name + n - 3, ".so") == 0) {
                dll_name[n - 3] = '\0';
                if (strncmp(dll_name, "lib", 3) == 0) {
                    memmove(dll_name, dll_name + 3, strlen(dll_name + 3) + 1);
                }
                strncat(dll_name, ".dll", sizeof(dll_name) - strlen(dll_name) - 1);
            }
            char alt[512];
            snprintf(alt, sizeof(alt), "build-win/lib/%s", dll_name);
            nd->lib_handle = dlopen(alt, dlflags);
            if (nd->lib_handle)
                LOG_WARN("launcher",
                         "node '%s': configured library '%s' failed to load; "
                         "loaded FALLBACK '%s' instead",
                         nd->name, nd->library, alt);
        }
#endif
        if (!nd->lib_handle) {
            char why[640];
            const char* dlerr = dlerror();  /* dlerror() 调用即清除，只能取一次 */
            snprintf(why, sizeof(why), "dlopen %s failed: %s",
                     nd->library, dlerr ? dlerr : "(unknown)");
            nd->failed = true;
            ledger_fail(&led, nd, why);
            hook_watchdog_disarm(&load_wd);
            continue;
        }
        node_lifecycle_transition(nd, LC_LOADED, "dlopen ok");

        NodeGetPluginFn get_fn = (NodeGetPluginFn)dlsym(nd->lib_handle, NODE_PLUGIN_SYMBOL);
        if (!get_fn) {
            char why[384];
            snprintf(why, sizeof(why), "%s: symbol '%s' not found",
                     nd->library, NODE_PLUGIN_SYMBOL);
            nd->failed = true;
            ledger_fail(&led, nd, why);
            /* 先 disarm 外层再 dlclose（⑥ R9 两席 G1 嵌套看门狗）：
             * 否则析构楔死被误报 dlopen/get_plugin 且预算被吞。 */
            hook_watchdog_disarm(&load_wd);
            if (hook_watchdog_dlclose(nd->name, nd->lib_handle) != 0) {
                /* dlclose rc 进账（⑥ R10 架构席 G1）：可选节点
                 * 加载失败本走 DEGRADED 退 0，dlclose 同时失败
                 * （.so 仍映射、符号留驻）不得只点名不进账。 */
                LOG_ERROR("launcher",
                          "node '%s' dlclose failed after load "
                          "failure — exit will be nonzero", nd->name);
                g_lifecycle_violation = true;
            }
            nd->lib_handle = NULL;
            node_lifecycle_transition(nd, LC_UNLOADED, "no symbol");
            continue;
        }

        nd->plugin = get_fn();
        /* ABI + 生命周期钩子校验与 node_host 共用 node_plugin_validate，
         * 消双口径（此前 node_host 不查 ABI、两边都不查函数指针）。 */
        char verr[256];
        int vrc = node_plugin_validate(nd->plugin, verr, sizeof(verr));
        if (vrc < 0) {
            char why[640];
            snprintf(why, sizeof(why), "%s: %s", nd->library, verr);
            nd->failed = true;
            ledger_fail(&led, nd, why);
            nd->plugin = NULL;
            hook_watchdog_disarm(&load_wd);  /* R9 G1: 同 no-symbol */
            if (hook_watchdog_dlclose(nd->name, nd->lib_handle) != 0) {
                /* dlclose rc 进账（⑥ R10 架构席 G1）：可选节点
                 * 加载失败本走 DEGRADED 退 0，dlclose 同时失败
                 * （.so 仍映射、符号留驻）不得只点名不进账。 */
                LOG_ERROR("launcher",
                          "node '%s' dlclose failed after load "
                          "failure — exit will be nonzero", nd->name);
                g_lifecycle_violation = true;
            }
            nd->lib_handle = NULL;
            node_lifecycle_transition(nd, LC_UNLOADED, "validate fail");
            continue;
        }
        if (vrc == 1) {
            LOG_WARN("launcher",
                     "%s: plugin declares no ABI version (expected %u) — "
                     "loading as legacy, behavior may be undefined",
                     nd->library, NODE_PLUGIN_API_VERSION);
        }

        hook_watchdog_disarm(&load_wd);
        if (nd->plugin->name && strcmp(nd->plugin->name, nd->name) != 0)
            LOG_WARN("launcher",
                     "node '%s': plugin reports name '%s' (%s) — possible "
                     "wrong/stale library loaded for this node",
                     nd->name, nd->plugin->name, nd->library);
        /* init 失败不调 cleanup（契约：cleanup 要求 init 成功，
         * 失败时插件资源状态未知），直接 dlclose 卸载。 */
        int init_rc = node_call_init(nd, bus, transport, discovery,
                                     scheduler,
                                     nd->params_json[0]
                                         ? nd->params_json : NULL);
        if (init_rc != 0) {
            char why[128];
            snprintf(why, sizeof(why), "init() returned %d", init_rc);
            nd->failed = true;
            ledger_fail(&led, nd, why);
            nd->plugin = NULL;
            if (hook_watchdog_dlclose(nd->name, nd->lib_handle) != 0) {
                /* dlclose rc 进账（⑥ R10 架构席 G1）：可选节点
                 * 加载失败本走 DEGRADED 退 0，dlclose 同时失败
                 * （.so 仍映射、符号留驻）不得只点名不进账。 */
                LOG_ERROR("launcher",
                          "node '%s' dlclose failed after load "
                          "failure — exit will be nonzero", nd->name);
                g_lifecycle_violation = true;
            }
            nd->lib_handle = NULL;
            node_lifecycle_transition(nd, LC_UNLOADED, "init fail");
            continue;
        }

        LOG_INFO("launcher", "[%d/%d] loaded  %-16s  v%s — %s",
                 i + 1, g_node_count, nd->name,
                 nd->plugin->version ? nd->plugin->version : "?",
                 nd->plugin->description ? nd->plugin->description : "");
        loaded++;
        usleep((unsigned)stagger_ms * 1000);
    }

    if (interrupted) {
        LOG_ERROR("launcher", "interrupted during startup — not reporting "
                  "a partial pipeline as running");
        for (int i = g_node_count - 1; i >= 0; i--) {
            if (g_nodes[i].plugin) {
                node_call_cleanup(&g_nodes[i]);
                g_nodes[i].plugin = NULL;
            }
        }
#if !defined(_WIN32)
        (void)close_descendant_sweep(&led, shutdown_timeout_sec());
#endif
        (void)lifecycle_audit("dlopen");
        return ERR_INTERNAL;
    }

    /* depends 级联：依赖的节点没起来（哪怕它声明 optional），依赖者
     * 的运行前提就不成立。必需依赖者记失败；可选依赖者降级。 */
    for (int i = 0; i < g_node_count; i++) {
        NodeDesc* nd = &g_nodes[i];
        if (nd->failed || !nd->plugin) continue;
        for (int d = 0; d < nd->depends_count; d++) {
            int dep = find_node_index(nd->depends[d]);
            if (dep >= 0 && g_nodes[dep].failed) {
                char why[160];
                snprintf(why, sizeof(why), "dependency '%s' failed to start",
                         nd->depends[d]);
                nd->failed = true;
                ledger_fail(&led, nd, why);
                if (nd->optional) {
                    node_call_cleanup(nd);
                    nd->plugin = NULL;
                }
                break;
            }
        }
    }

    /* 必需节点有失败：不启动残缺 pipeline。已 init 的节点走 cleanup
     * 回收（未 start，不调 stop），非零退出并点名全部失败者。 */
    if (led.required_failed > 0) {
        LOG_ERROR("launcher",
                  "startup contract violated: %d required node(s) failed "
                  "[%s] — not starting a partial pipeline",
                  led.required_failed, led.required_names);
        for (int i = g_node_count - 1; i >= 0; i--) {
            if (g_nodes[i].plugin) {
                node_call_cleanup(&g_nodes[i]);
                g_nodes[i].plugin = NULL;
            }
        }
#if !defined(_WIN32)
        (void)close_descendant_sweep(&led, shutdown_timeout_sec());
#endif
        (void)lifecycle_audit("dlopen");
        return ERR_NOT_FOUND;
    }
    if (loaded == 0 && !(replay && replay->enabled)) {
        LOG_ERROR("launcher",
                  "no node loaded (%d configured, %d attempted) — "
                  "refusing to idle as if running",
                  g_node_count, attempted);
#if !defined(_WIN32)
        (void)close_descendant_sweep(&led, shutdown_timeout_sec());
#endif
        (void)lifecycle_audit("dlopen");
        return ERR_NOT_FOUND;
    }

    /* 启动所有已初始化的节点（留微小间隔避免多节点广播同一 topic 时
     * 在微秒级内连续 publish 导致频率估算出现尖峰，如 node_info 的 52kHz）。
     * start() 返回值此前被丢弃：启动失败的节点照样报 started。 */
    for (int i = 0; i < g_node_count; i++) {
        NodeDesc* nd = &g_nodes[i];
        if (!nd->plugin || nd->failed) continue;
        if (!g_running) { interrupted = true; break; }
        /* start 阶段级联复查：可选依赖 start() 刚失败时，必需依赖者
         * 不许照常 start（init 阶段级联看不到 start 失败）。 */
        const char* bad_dep = failed_dependency(nd);
        if (bad_dep) {
            char why[160];
            snprintf(why, sizeof(why), "dependency '%s' failed to start",
                     bad_dep);
            nd->failed = true;
            ledger_fail(&led, nd, why);
            if (nd->optional) {
                node_call_cleanup(nd);
                nd->plugin = NULL;
            }
            continue;
        }
        int start_rc = node_call_start(nd);
        if (start_rc != 0) {
            char why[128];
            snprintf(why, sizeof(why), "start() returned %d", start_rc);
            nd->failed = true;
            ledger_fail(&led, nd, why);
            /* start 失败不分必需/可选一律 stop+cleanup（契约
             * node_plugin.h；⑥ R7 两席 H1：必需路径此前只在
             * 关停循环 stop started 节点，start-failed 节点
             * INITED 直接 cleanup，部分启动线程没收到 stop）。 */
            node_call_stop(nd);
            node_call_cleanup(nd);
            nd->plugin = NULL;
            continue;
        }
        nd->started = true;
        LOG_INFO("launcher", "  started %s", nd->name);
        usleep(5000);  /* 5ms stagger — 总计 <50ms，用户无感 */
    }
    if (led.required_failed > 0) {
        LOG_ERROR("launcher",
                  "startup contract violated: %d required node(s) failed "
                  "to start [%s] — shutting down",
                  led.required_failed, led.required_names);
        for (int i = g_node_count - 1; i >= 0; i--)
            if (g_nodes[i].plugin && g_nodes[i].started) node_call_stop(&g_nodes[i]);
        sleep(1);
        for (int i = g_node_count - 1; i >= 0; i--) {
            if (g_nodes[i].plugin) {
                node_call_cleanup(&g_nodes[i]);
                g_nodes[i].plugin = NULL;
            }
        }
#if !defined(_WIN32)
        (void)close_descendant_sweep(&led, shutdown_timeout_sec());
#endif
        (void)lifecycle_audit("dlopen");
        return ERR_INTERNAL;
    }

    if (interrupted) {
        LOG_ERROR("launcher", "interrupted during startup — shutting down "
                  "the %d node(s) already started", count_started_nodes());
        for (int i = g_node_count - 1; i >= 0; i--)
            if (g_nodes[i].plugin && g_nodes[i].started) node_call_stop(&g_nodes[i]);
        sleep(1);
        for (int i = g_node_count - 1; i >= 0; i--) {
            if (g_nodes[i].plugin) {
                node_call_cleanup(&g_nodes[i]);
                g_nodes[i].plugin = NULL;
            }
        }
#if !defined(_WIN32)
        (void)close_descendant_sweep(&led, shutdown_timeout_sec());
#endif
        (void)lifecycle_audit("dlopen");
        return ERR_INTERNAL;
    }
    /* 摘要计数与真实 started 对账：loaded 含 start 失败的可选节点，
     * 此前唯一可选节点失败也报「1 node(s) running」退 0。 */
    int running = count_started_nodes();
    if (running == 0 && !(replay && replay->enabled)) {
        LOG_ERROR("launcher",
                  "0 node(s) running (%d configured, %d loaded, %d optional "
                  "failed [%s]) — refusing to idle as if running",
                  g_node_count, loaded, led.optional_failed,
                  led.optional_names);
        for (int i = g_node_count - 1; i >= 0; i--) {
            if (g_nodes[i].plugin) {
                node_call_cleanup(&g_nodes[i]);
                g_nodes[i].plugin = NULL;
            }
        }
#if !defined(_WIN32)
        (void)close_descendant_sweep(&led, shutdown_timeout_sec());
#endif
        (void)lifecycle_audit("dlopen");
        return ERR_NOT_FOUND;
    }
    if (led.optional_failed > 0)
        LOG_WARN("launcher",
                 "DEGRADED: %d optional node(s) failed [%s]; "
                 "%d node(s) running (%ds)",
                 led.optional_failed, led.optional_names, running, duration);
    else
        LOG_INFO("launcher", "all nodes running (%d node(s), %ds) — dashboard: http://localhost:8800", running, duration);

    /* 参数服务：必须在所有 init() 之后启动 —— 节点的 param_register_* 经符号
     * interposition 写进本进程这份 registry，此刻才齐全。启动失败不致命，
     * 只是失去远程调参能力，pipeline 照跑。 */
    /* 注册失败汇总：节点 init 普遍忽略 param_register_* 返回值，
     * registry 已逐条 stderr+计数，此处再汇总告警不让问题沉底。 */
    if (param_registration_error_count() > 0)
        LOG_WARN("launcher", "%d param registration(s) failed during node init "
                 "(see [param] lines above) — affected params may be missing/clamped",
                 param_registration_error_count());
    ParamBridgeServer* param_srv = param_bridge_server_start(NULL);
    if (param_srv)
        LOG_INFO("launcher", "param bridge listening (%d params) — "
                 "flowctl param set <name> <value>", param_count());
    else
        LOG_WARN("launcher", "param bridge failed to start — remote tuning unavailable");

    int run_rc = 0;
    if (replay && replay->enabled) {
        int replay_rc = run_replay(replay, false, bus, transport, duration);
        if (replay_rc != ERR_OK) { g_running = 0; run_rc = replay_rc; }
    } else {
        /* 等待运行时间或信号: duration ≤ 0 表示持续运行直到 Ctrl+C */
        if (duration > 0) {
            for (int t = 0; t < duration && g_running; t++) {
                sleep(1);
#if !defined(_WIN32)
                record_descendants(false);  /* 登记插件派生后代 */
#endif
            }
        } else {
            LOG_INFO("launcher", "running indefinitely — press Ctrl+C to stop");
            while (g_running) {
                sleep(1);
#if !defined(_WIN32)
                record_descendants(false);
#endif
            }
        }
    }

    /* 优雅停止 */
    LOG_INFO("launcher", "stopping nodes...");
    /* 先停参数服务：之后 registry 里的值不会再被外部改动，节点可以安心退出。 */
    param_bridge_server_stop(param_srv);
    for (int i = g_node_count - 1; i >= 0; i--) {
        if (g_nodes[i].plugin && g_nodes[i].started) { node_call_stop(&g_nodes[i]); }
    }
    sleep(1);  /* 给线程时间退出 */
    for (int i = g_node_count - 1; i >= 0; i--) {
        if (g_nodes[i].plugin) {
            node_call_cleanup(&g_nodes[i]);
            LOG_INFO("launcher", "  stopped %s", g_nodes[i].name);
        }
        /* NOTE: dlclose 延迟到 message_bus_destroy 之后执行。
         * MessageBus 的 dispatch 线程在 bus 销毁前仍在运行，可能调用
         * 节点注册的订阅回调；若提前 dlclose 卸载了 .so 代码段，
         * dispatch 线程就会跳转到已解除映射的内存 → SIGSEGV。 */
    }
#if !defined(_WIN32)
    /* stop/cleanup 后残留派生进程 = 孤儿：末扫闭环 TERM→KILL，
     * 忽略 TERM 被强杀/放弃/监督降级都非零收尾，不退 0 藏孤儿。 */
    {
        int sweep_killed =
            close_descendant_sweep(&led, shutdown_timeout_sec());
        if ((sweep_killed > 0 || g_orphan_sigkill_unattributed ||
             g_descendant_abandoned || g_supervision_degraded) &&
            run_rc == 0)
            run_rc = ERR_INTERNAL;
    }
#endif
    if (!lifecycle_audit("dlopen") && run_rc == 0)
        run_rc = ERR_INTERNAL;
    return run_rc;
}

/* ── fork+exec 多进程模式 ─────────────────────────────────── */

static pid_t launch_node_process(NodeDesc* nd, const char* self_exe,
                                 const char* config_path, int duration) {
#if defined(_WIN32)
    (void)nd; (void)self_exe; (void)config_path; (void)duration;
    LOG_WARN("launcher", "--multi is not supported on native Windows; use single-process mode");
    return -1;
#else
    /* readiness pipe：host 在 init+start 成功后写 1 字节。依赖者
     * spawn 前与摘要前有界 settle 等这个回执，堵「可选依赖慢失败
     * （teardown 慢于 stagger）必需依赖者照常拉起」的快照竞态。
     * 信任边界：fd 经 env 传给 host，插件代码在 host 内运行、
     * init/start 期间可见该 fd，理论上可提前伪造回执或 fork
     * 孙进程持有写端——插件是可信代码，settle 只证 host 报告
     * ready，不证插件诚实/服务就绪（⑥ R3 可靠性席 G2 明说）。 */
    int ready_pipe[2];
    if (pipe(ready_pipe) != 0) {
        LOG_WARN("launcher", "pipe for %s readiness: %s", nd->name,
                 strerror(errno));
        return -1;
    }
    /* 读端不进子进程（exec 后自动关），写端保留给本节点 host。 */
    fcntl(ready_pipe[0], F_SETFD, FD_CLOEXEC);
    pid_t launcher_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        LOG_WARN("launcher", "fork %s: %s", nd->name, strerror(errno));
        close(ready_pipe[0]); close(ready_pipe[1]);
        return -1;
    }
    if (pid == 0) {
        close(ready_pipe[0]);
        char fd_str[16];
        snprintf(fd_str, sizeof(fd_str), "%d", ready_pipe[1]);
        setenv("FLOW_NODE_HOST_READY_FD", fd_str, 1);
#if defined(__linux__)
        /* launcher 被 SIGKILL/崩溃时 host 收到 SIGTERM 优雅退出，
         * 不留整队孤儿持有 SHM/端口。设置跨 exec 保留；孙进程
         * 不继承此保护（节点自派生进程须自清，登记残余）。 */
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        /* 父死竞态兜底：与 fork 前捕获的 launcher pid 比对。此前
         * 只查 ppid==1，launcher 被 subreaper（systemd user session/
         * docker --init/tmux）收养形态下父死后 ppid 是 subreaper
         * 而非 1，PDEATHSIG 永不触发、host 成孤儿（⑥ R3 两席 G1）。 */
        if (getppid() != launcher_pid) _exit(1);
#endif
        /* 独立进程组：关停时整组信号，未脱组孙进程一并关停；
         * setsid 脱组者靠 subreaper 收养 + 后代登记回收（R4）。 */
        setpgid(0, 0);
        char dur_str[16];
        snprintf(dur_str, sizeof(dur_str), "%d", duration);
        /* exec flow_node_host (与 launcher 同目录): 每个节点在独立进程内
         * dlopen 自己的 .so 并走 IPC 桥接。复用与单进程模式相同的节点插件,
         * 不再依赖已移除的 flow_e2e --role 单体 demo。 */
        char host_path[512];
        const char* slash = strrchr(self_exe, '/');
        /* 用 snprintf 从「目录前缀 + 可执行文件名」安全拼接, 避免 strcpy 越界。 */
        int n;
        if (slash) {
            int dir_len = (int)(slash + 1 - self_exe);  /* 含末尾 '/' */
            n = snprintf(host_path, sizeof(host_path), "%.*sflow_node_host", dir_len, self_exe);
        } else {
            n = snprintf(host_path, sizeof(host_path), "./flow_node_host");
        }
        if (n < 0 || n >= (int)sizeof(host_path)) {
            LOG_WARN("launcher", "node_host path too long for %s", nd->name);
            _exit(1);
        }
        char* args[] = { host_path, (char*)config_path, (char*)nd->name, dur_str, NULL };
        execv(host_path, args);
        perror("execv"); _exit(1);
    }
    setpgid(pid, pid);  /* 与子进程 setpgid 竞态容忍：任一成功即可 */
#if defined(__linux__)
    /* 记录组长 starttime 绑身份：残留组信号/后代认亲时防 pid/
     * pgid 复用误杀（⑥ R4）。读不到记 0，身份校验降级明说。 */
    {
        ProcInfo info;
        nd->leader_starttime =
            read_proc_info(pid, &info) ? info.starttime : 0;
        if (!nd->leader_starttime) {
            LOG_ERROR("launcher",
                      "node '%s' leader starttime unreadable — "
                      "identity check degraded to pid-only until "
                      "reap, exit will be nonzero", nd->name);
            g_supervision_degraded = true;
        }
    }
#endif
    /* 所有权登记（spawn 点断言）：launcher 唯一 fork 点在此登记
     * 组长 pid+starttime；此后一切未登记直系子进程按契约是节点
     * 后代。登记失败置监督降级非零，不静默失去所有权记录。 */
    if (!register_launcher_child(pid, nd->leader_starttime, false))
        g_supervision_degraded = true;
    close(ready_pipe[1]);
    nd->ready_fd = ready_pipe[0];
    nd->ready = false;
    fcntl(nd->ready_fd, F_SETFL, O_NONBLOCK);
    return pid;
#endif
}

#if !defined(_WIN32)
static bool poll_node_ready(NodeDesc* nd);
/**
 * 关停全部存活子进程、残留进程组与登记后代：SIGTERM → 限时等待
 * → SIGKILL 升级。超时被强杀记入 ledger（必需节点强杀使 launcher
 * 非零退出）。组长已回收但组内/脱组后代残留时逐个验身份信号——
 * setsid 孙进程此前成孤儿 ppid=1 存活且 launcher 退 0（⑥ R3
 * 可靠性席 H1 亲跑实锤，R4 subreaper+后代登记收口）。
 * 关停期回收的异常 status 也记账，不丢弃。
 * @return 被 SIGKILL 强杀的节点/进程组/后代数
 */
static bool shutdown_work_remains(void) {
    for (int i = 0; i < g_node_count; i++) {
        NodeDesc* nd = &g_nodes[i];
        if (nd->pid <= 0) continue;
        if (!nd->reaped) return true;
        if (node_group_exists(nd)) return true;
    }
    if (tracked_descendants_live(-2, false)) return true;
    return adopted_children_live();
}

static void reap_one_shutdown(StartLedger* led, NodeDesc* nd) {
    if (nd->pid <= 0 || nd->reaped) return;
    int status;
    pid_t done = waitpid(nd->pid, &status, WNOHANG);
    if (done != nd->pid && !(done < 0 && errno == ECHILD)) return;
    nd->reaped = true;
    unregister_launcher_child(nd->pid, nd->leader_starttime);
    node_lifecycle_transition(nd, LC_EXITED, "waitpid");
    node_lifecycle_transition(nd, LC_REAPED, "waitpid");
    (void)poll_node_ready(nd);  /* 回执可能已在 pipe 里，先读再关 */
    if (done != nd->pid) return;
    /* 关停窗口内崩溃（非零码/信号）记账：此前 status 丢弃，
     * 必需节点关停期崩溃 launcher 可退 0。ledger 去重防重复。 */
    char why[160] = "";
    if (WIFEXITED(status) && WEXITSTATUS(status) != 0)
        snprintf(why, sizeof(why), "exited with code %d during shutdown",
                 WEXITSTATUS(status));
    else if (WIFSIGNALED(status) && WTERMSIG(status) != SIGKILL)
        snprintf(why, sizeof(why), "killed by signal %d during shutdown",
                 WTERMSIG(status));
    if (why[0]) {
        nd->failed = true;
        ledger_fail(led, nd, why);
    }
}

/* 关停末扫闭环（⑥ R5，R6 fork 链双界）：此前 SIGKILL 后最后一扫
 * 只打日志「still present — abandoning」，关停窗口临终 fork 的
 * 脱组子代登记到了也不信号，可选形态下退 0 留孤儿（R4 两席
 * H2/G2）。R5 闭环给 newcomer 一次完整 TERM 宽限，但代代
 * fork-on-TERM 的链（每代收 TERM 时 fork 下一代再退出）可熬穿
 * 固定总截止：abandoned 非零不假成功，末代仍存活（R5 两席
 * G4/G1）。R6 改双界：
 *   - 每代 newcomer（以 pid+starttime 身份识别的新后代批次）续
 *     一次完整 TERM 宽限，逐代信号→超时 SIGKILL 记账；
 *   - 总上限封顶：代数 ≤64 且总时长 ≤ max(30s, 4×(timeout+5s))，
 *     超界置 g_descendant_abandoned 非零收尾并点名代数——有界
 *     清扫边界明说，不宣称对无限 fork 链保证回收，只保证超界
 *     必非零、界内逐代回收。
 * 已 SIGKILL 过的残留只短等 1s 复核，不把正常楔死关停再拖一轮。
 * dlopen 模式 stop/cleanup 后残留后代也走此闭环（节点 pid=0、
 * 后代归属未知）。运行期不对称说明：dlopen 插件 fork 的直系
 * 子进程 ppid 本就是 launcher 且节点仍在运行，运行期只登记不
 * 信号（合法 helper 不误杀），stop/cleanup 后残留才信号；multi
 * 运行期只信号组长已回收的孤儿后代。两模式口径一致：后代不得
 * outlive 节点，信号时点在节点终结之后。
 * @return 本闭环 SIGKILL 的后代/组数 */
typedef struct {
    pid_t    pid;
    uint64_t starttime;
    bool     used;
} SweepSeen;
/* seen 哈希集（⑥ R7 架构席 G3）：此前每轮候选对 seen 线性扫，
 * 后代上万时每 50ms 一轮 O(后代×seen) 二次项。开放寻址哈希
 * pid+starttime 摊还 O(1)；扩容失败置降级并按 newcomer 处理
 * （续宽限仍受总上限封顶）。 */
static unsigned sweep_seen_hash(pid_t pid, uint64_t starttime) {
    uint64_t x = (uint64_t)(unsigned)pid * 2654435761ULL ^ starttime;
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
    return (unsigned)x;
}
static bool sweep_seen_contains(const SweepSeen* seen, int cap,
                                pid_t pid, uint64_t starttime) {
    if (!seen || cap <= 0) return false;
    unsigned mask = (unsigned)(cap - 1);
    unsigned h = sweep_seen_hash(pid, starttime) & mask;
    while (seen[h].used) {
        if (seen[h].pid == pid && seen[h].starttime == starttime)
            return true;
        h = (h + 1) & mask;
    }
    return false;
}
/* 返回 false = 扩容失败（调用方置降级）。 */
static bool sweep_seen_add(SweepSeen** seen_io, int* cap_io,
                           int* count_io, pid_t pid,
                           uint64_t starttime) {
    if ((*count_io + 1) * 10 > *cap_io * 7) {
        int new_cap = *cap_io ? *cap_io * 2 : 128;
        SweepSeen* grown = calloc((size_t)new_cap, sizeof(*grown));
        if (!grown) return false;
        for (int i = 0; i < *cap_io; i++) {
            if (!(*seen_io)[i].used) continue;
            unsigned mask = (unsigned)(new_cap - 1);
            unsigned h = sweep_seen_hash((*seen_io)[i].pid,
                                         (*seen_io)[i].starttime) & mask;
            while (grown[h].used) h = (h + 1) & mask;
            grown[h] = (*seen_io)[i];
        }
        free(*seen_io);
        *seen_io = grown;
        *cap_io = new_cap;
    }
    unsigned mask = (unsigned)(*cap_io - 1);
    unsigned h = sweep_seen_hash(pid, starttime) & mask;
    while ((*seen_io)[h].used) h = (h + 1) & mask;
    (*seen_io)[h].pid = pid;
    (*seen_io)[h].starttime = starttime;
    (*seen_io)[h].used = true;
    (*count_io)++;
    return true;
}
#define SWEEP_MAX_GENERATIONS 64

static int close_descendant_sweep(StartLedger* led, int timeout_sec) {
    int killed = 0;
    uint64_t start = clock_now_monotonic_wall_us();
    uint64_t sweep_deadline = start + 1000000ULL;
    uint64_t hard_cap_sec = (uint64_t)(4 * (timeout_sec + 5));
    if (hard_cap_sec < 30) hard_cap_sec = 30;
    uint64_t hard_deadline = start + hard_cap_sec * 1000000ULL;
    uint64_t kill_at = 0;  /* 未登记收养者的 TERM 宽限截止 */
    int generations = 0;
    SweepSeen* seen = NULL;
    int seen_count = 0, seen_cap = 0;
    uint64_t empty_since = 0;
    for (;;) {
        record_descendants(true);
        reap_adopted_zombies();
        for (int i = 0; i < g_node_count; i++)
            reap_one_shutdown(led, &g_nodes[i]);
        if (!shutdown_work_remains()) {
            /* settle 窗口：代代 fork 链里父代死亡与子代被 subreaper
             * 收养/登记之间存在竞态，单次扫描为空不证明链已断
             * （CI 实测 gens=2 alive=1 干净退出漏孤儿）。见过后代
             * 时要求空态持续 300ms（期间反复重扫）才收尾；从未
             * 见过后代的正常关停不加延迟。 */
            if (generations == 0 && seen_count == 0) break;
            uint64_t now_empty = clock_now_monotonic_wall_us();
            if (!empty_since) empty_since = now_empty;
            if (now_empty - empty_since >= 300000ULL) break;
            usleep(50000);
            continue;
        }
        empty_since = 0;
        uint64_t now = clock_now_monotonic_wall_us();
        /* 身份识别 newcomer 批次：登记表 active 后代 + 直扫收养
         * 子进程中出现未见过的 pid+starttime = 新一代。扩容失败
         * 时 seen 不完整，置降级并按 newcomer 处理（续宽限仍受
         * 总上限封顶，不会永不收尾）。 */
        bool new_batch = false;
#if defined(__linux__)
        for (int pass = 0; pass < 2; pass++) {
            int n = pass == 0 ? g_descendant_cap : g_proc_count;
            for (int i = 0; i < n; i++) {
                pid_t pid;
                uint64_t starttime;
                if (pass == 0) {
                    if (!g_descendants[i].active) continue;
                    pid = g_descendants[i].pid;
                    starttime = g_descendants[i].starttime;
                } else {
                    const ProcInfo* pi = &g_proc_snapshot[i];
                    if (pi->ppid != getpid() || pi->state == 'Z' ||
                        is_node_leader_pid(pi->pid, pi->starttime) ||
                        is_exempt_child(pi->pid, pi->starttime))
                        continue;
                    pid = pi->pid;
                    starttime = pi->starttime;
                }
                if (sweep_seen_contains(seen, seen_cap, pid,
                                        starttime))
                    continue;
                new_batch = true;
                if (!sweep_seen_add(&seen, &seen_cap, &seen_count,
                                    pid, starttime))
                    g_supervision_degraded = true;
            }
        }
#endif
        if (new_batch && generations < SWEEP_MAX_GENERATIONS &&
            now < hard_deadline) {
            generations++;
            uint64_t grace_end = now +
                (uint64_t)timeout_sec * 1000000ULL + 5000000ULL;
            if (grace_end > hard_deadline) grace_end = hard_deadline;
            if (grace_end > sweep_deadline) sweep_deadline = grace_end;
            kill_at = now + (uint64_t)timeout_sec * 1000000ULL;
            LOG_WARN("launcher",
                     "descendant generation %d appeared during "
                     "shutdown sweep — signalling and waiting for "
                     "clean exit (bounded sweep: max %d generations, "
                     "%" PRIu64 "s total)",
                     generations, SWEEP_MAX_GENERATIONS, hard_cap_sec);
        }
        if (now >= sweep_deadline) {
            g_descendant_abandoned = true;
            LOG_ERROR("launcher",
                      "descendant(s) still present at shutdown "
                      "sweep deadline after %d generation(s) — "
                      "abandoning, exit nonzero", generations);
            break;
        }
        (void)signal_tracked_descendants(-2, SIGTERM, false);
        if (adopted_children_live())
            (void)signal_adopted_children(SIGTERM);
        /* TERM 宽限到期仍活：逐个 SIGKILL 并记账。 */
        now = clock_now_monotonic_wall_us();
        for (int i = 0; i < g_descendant_cap; i++) {
            TrackedDescendant* td = &g_descendants[i];
            if (!td->active || td->kill_sent || !td->term_sent_us)
                continue;
            if (now - td->term_sent_us <
                (uint64_t)timeout_sec * 1000000ULL)
                continue;
            if (!tracked_descendant_alive(td)) continue;
            if (td->node_idx >= 0) {
                NodeDesc* nd = &g_nodes[td->node_idx];
                char why[192];
                snprintf(why, sizeof(why),
                         "descendant pid=%d remained %ds during "
                         "shutdown sweep (ignored SIGTERM) — SIGKILL",
                         (int)td->pid, timeout_sec);
                nd->failed = true;
                ledger_fail(led, nd, why);
            } else {
                LOG_ERROR("launcher",
                          "adopted orphan pid=%d ignored SIGTERM "
                          "during shutdown sweep — SIGKILL",
                          (int)td->pid);
                g_orphan_sigkill_unattributed = true;
            }
            kill(td->pid, SIGKILL);
            td->kill_sent = true;
            killed++;
        }
        if (kill_at && now >= kill_at) {
            if (adopted_untracked_live()) {
                LOG_ERROR("launcher",
                          "untracked adopted orphan(s) remained "
                          "during shutdown sweep — SIGKILL");
                (void)signal_adopted_children(SIGKILL);
                g_orphan_sigkill_unattributed = true;
                killed++;
            }
            for (int i = 0; i < g_node_count; i++) {
                NodeDesc* nd = &g_nodes[i];
                if (nd->pid > 0 && nd->reaped &&
                    node_group_exists(nd)) {
                    char why[192];
                    snprintf(why, sizeof(why),
                             "process group remained during "
                             "shutdown sweep — SIGKILL");
                    nd->failed = true;
                    ledger_fail(led, nd, why);
                    kill_node_group(nd, SIGKILL);
                    killed++;
                }
            }
            kill_at = now + 1000000ULL;  /* 复核节奏，不每轮重复记账 */
        }
        usleep(50000);
    }
    free(seen);
    reap_adopted_zombies();
    return killed;
}

static int shutdown_children(StartLedger* led) {
    int timeout_sec = shutdown_timeout_sec();
    record_descendants(true);
    reap_adopted_zombies();
    bool any = false;
    for (int i = 0; i < g_node_count; i++) {
        NodeDesc* nd = &g_nodes[i];
        if (nd->pid <= 0) continue;
        if (!nd->reaped) {
            kill_node_group(nd, SIGTERM);
            if (!nd->term_sent_us)
                nd->term_sent_us = clock_now_monotonic_wall_us();
            any = true;
        } else if (node_group_exists(nd)) {
            LOG_WARN("launcher",
                     "node '%s' leader exited but its process group "
                     "(pgid=%d) still has members — signalling "
                     "grandchildren", nd->name, (int)nd->pid);
            kill_node_group(nd, SIGTERM);
            if (!nd->orphan_term_us)
                nd->orphan_term_us = clock_now_monotonic_wall_us();
            any = true;
        }
    }
    /* 脱组/收养后代进程组信号够不着，逐个验身份 SIGTERM。
     * 只剩收养孤儿（无组长/组/登记）时 any 也必须成立，此前
     * 直接 return 0 留孤儿。 */
    if (signal_tracked_descendants(-2, SIGTERM, false) > 0) any = true;
    if (signal_adopted_children(SIGTERM) > 0) any = true;
    if (!any) {
        reap_adopted_zombies();
        return 0;
    }

    uint64_t deadline = clock_now_monotonic_wall_us() +
                        (uint64_t)timeout_sec * 1000000ULL;
    while (shutdown_work_remains() &&
           clock_now_monotonic_wall_us() < deadline) {
        for (int i = 0; i < g_node_count; i++)
            reap_one_shutdown(led, &g_nodes[i]);
        reap_adopted_zombies();
        record_descendants(false);
        /* 关停中新成孤儿的后代（组长刚死）补 SIGTERM。 */
        (void)signal_tracked_descendants(-2, SIGTERM, true);
        if (adopted_children_live())
            (void)signal_adopted_children(SIGTERM);
        if (shutdown_work_remains()) usleep(50000);
    }

    int killed = 0;
    for (int i = 0; i < g_node_count; i++) {
        NodeDesc* nd = &g_nodes[i];
        if (nd->pid <= 0) continue;
        if (!nd->reaped) {
            char why[160];
            snprintf(why, sizeof(why),
                     "ignored SIGTERM for %ds during shutdown — SIGKILL",
                     timeout_sec);
            nd->failed = true;
            ledger_fail(led, nd, why);
            kill_node_group(nd, SIGKILL);
            (void)signal_tracked_descendants(i, SIGKILL, false);
            killed++;
        } else if (node_group_exists(nd)) {
            char why[192];
            snprintf(why, sizeof(why),
                     "process group remained %ds after leader exit "
                     "(grandchildren ignored SIGTERM) — SIGKILL",
                     timeout_sec);
            nd->failed = true;
            ledger_fail(led, nd, why);
            kill_node_group(nd, SIGKILL);
            (void)signal_tracked_descendants(i, SIGKILL, false);
            killed++;
        } else if (tracked_descendants_live(i, false)) {
            char why[192];
            snprintf(why, sizeof(why),
                     "descendants remained %ds after leader exit "
                     "(setsid grandchildren ignored SIGTERM) — SIGKILL",
                     timeout_sec);
            nd->failed = true;
            ledger_fail(led, nd, why);
            (void)signal_tracked_descendants(i, SIGKILL, false);
            killed++;
        }
    }
    if (tracked_descendants_live(-1, false)) {
        LOG_ERROR("launcher",
                  "adopted orphan descendant(s) remained %ds during "
                  "shutdown — SIGKILL", timeout_sec);
        (void)signal_tracked_descendants(-1, SIGKILL, false);
        killed++;
    }
    /* SIGKILL 后限时回收：D 状态子进程/孙进程仍可永久挂，不许
     * 阻塞 waitpid 把 launcher 一起拖死；超时点名放弃。 */
    uint64_t kill_deadline = clock_now_monotonic_wall_us() + 5000000ULL;
    while (shutdown_work_remains() &&
           clock_now_monotonic_wall_us() < kill_deadline) {
        for (int i = 0; i < g_node_count; i++)
            reap_one_shutdown(led, &g_nodes[i]);
        reap_adopted_zombies();
        if (shutdown_work_remains()) usleep(50000);
    }
    /* 末扫闭环：临终 fork 的后代信号→等待→升级，不只观测。 */
    killed += close_descendant_sweep(led, timeout_sec);
    for (int i = 0; i < g_node_count; i++) {
        NodeDesc* nd = &g_nodes[i];
        if (nd->ready_fd >= 0) { close(nd->ready_fd); nd->ready_fd = -1; }
    }
    reap_adopted_zombies();
    return killed;
}

/* depends 运行时传递级联：任一依赖失败，全部传递依赖者前提不成立。
 * 必需依赖者记失败并要求关停全队；可选依赖者记降级并 SIGTERM 其
 * 进程组（此前只级联直接必需依赖者，A(optional)←B(optional)←
 * C(required) 中 A 死后 B/C 照常运行，⑥ R3 架构席 H1）。 */
static void cascade_dependents(StartLedger* led, bool* required_died) {
    bool changed = true;
    while (changed) {
        changed = false;
        for (int i = 0; i < g_node_count; i++) {
            NodeDesc* dep = &g_nodes[i];
            if (dep->failed || !dep->auto_start || dep->replay_disabled)
                continue;
            const char* bad = failed_dependency(dep);
            if (!bad) continue;
            char why[192];
            snprintf(why, sizeof(why), "dependency '%s' failed", bad);
            dep->failed = true;
            ledger_fail(led, dep, why);
            changed = true;
            if (!dep->optional) {
                *required_died = true;
            } else if (dep->pid > 0 && !dep->reaped) {
                LOG_WARN("launcher",
                         "stopping optional dependent '%s' "
                         "(dependency '%s' failed)", dep->name, bad);
                kill_node_group(dep, SIGTERM);
                (void)signal_tracked_descendants(i, SIGTERM, false);
                dep->term_sent_us = clock_now_monotonic_wall_us();
            }
        }
    }
}

/**
 * 非阻塞回收已退出子进程并按契约记账。
 * 异常退出 = 非零码 / 信号 / 提前退出（duration 未到或无限运行中退出）。
 * 异常死亡触发传递级联；组长回收后进程组残留（孙进程）立即
 * SIGTERM 整组，监护/关停负责升级 SIGKILL。
 * @return 本轮回收数；*required_died 置 true 表示有必需节点异常退出
 *         （或级联），调用方应关停 pipeline。
 */
static int reap_exited_children(StartLedger* led, uint64_t start_us,
                                int duration, bool* required_died) {
    record_descendants(false);
    int reaped = 0;
    for (int idx = 0; idx < g_node_count; idx++) {
        NodeDesc* nd = &g_nodes[idx];
        if (nd->pid <= 0 || nd->reaped) continue;
        int status;
        pid_t done = waitpid(nd->pid, &status, WNOHANG);
        if (done != nd->pid) continue;
        nd->reaped = true;
        unregister_launcher_child(nd->pid, nd->leader_starttime);
        node_lifecycle_transition(nd, LC_EXITED, "waitpid");
        node_lifecycle_transition(nd, LC_REAPED, "waitpid");
        reaped++;
        /* ready 回执可能已写进 pipe 后 host 才退出：关 fd 前先读，
         * 否则 ready 计数低估、摘要与事实不符（⑥ R3 可靠性席 G3）。 */
        (void)poll_node_ready(nd);
        if (nd->ready_fd >= 0) { close(nd->ready_fd); nd->ready_fd = -1; }
        /* 孙进程残留：组长已回收但组内还有成员，立即整组 SIGTERM，
         * 不等关停阶段（否则可选节点孙进程整轮运行期持有 SHM/端口）。
         * setsid 脱组者组信号够不着：后代登记 + subreaper 收养
         * 逐个验身份 SIGTERM（R4）。 */
        record_descendants(true);
        reap_adopted_zombies();
        if (node_group_exists(nd)) {
            LOG_WARN("launcher",
                     "node '%s' leader exited but process group "
                     "(pgid=%d) remains — SIGTERM to grandchildren",
                     nd->name, (int)nd->pid);
            kill_node_group(nd, SIGTERM);
            nd->orphan_term_us = clock_now_monotonic_wall_us();
        }
        if (signal_tracked_descendants(idx, SIGTERM, true) > 0 &&
            !nd->orphan_term_us)
            nd->orphan_term_us = clock_now_monotonic_wall_us();
        (void)signal_tracked_descendants(-1, SIGTERM, true);
        double elapsed = (double)(clock_now_monotonic_wall_us() - start_us) / 1e6;
        char why[256] = "";
        if (WIFEXITED(status) && WEXITSTATUS(status) != 0)
            snprintf(why, sizeof(why), "exited with code %d after %.1fs",
                     WEXITSTATUS(status), elapsed);
        else if (WIFSIGNALED(status))
            snprintf(why, sizeof(why), "killed by signal %d after %.1fs",
                     WTERMSIG(status), elapsed);
        else if (WIFEXITED(status) &&
                 (duration <= 0 ||
                  elapsed < (double)duration -
                                (duration >= 10 ? 1.0 : 0.2)))
            snprintf(why, sizeof(why),
                     "exited cleanly but early after %.1fs (duration=%ds)",
                     elapsed, duration);
        if (!why[0]) {
            LOG_INFO("launcher", "node '%s' exited cleanly (%.1fs)",
                     nd->name, elapsed);
            continue;
        }
        nd->failed = true;
        ledger_fail(led, nd, why);
        if (!nd->optional) *required_died = true;
        cascade_dependents(led, required_died);
    }
    return reaped;
}

/* readiness 回执轮询：host init+start 成功后写 1 字节。 */
static bool poll_node_ready(NodeDesc* nd) {
    if (nd->ready) return true;
    if (nd->ready_fd < 0) return false;
    char buf;
    ssize_t n = read(nd->ready_fd, &buf, 1);
    if (n > 0) {
        nd->ready = true;
        /* 回执可能在组长退出后才被读到（reap 时先读 pipe）：此时
         * progression 已 EXITED/REAPED，只记 ready 事实不回退状态。 */
        if (nd->lifecycle == LC_SPAWNED)
            node_lifecycle_transition(nd, LC_READY, "ready receipt");
        close(nd->ready_fd); nd->ready_fd = -1;
        return true;
    }
    if (n == 0) {  /* EOF：host 未报告 ready 就退出/关 fd */
        close(nd->ready_fd); nd->ready_fd = -1;
    }
    return false;
}

/* 有界 settle：等节点报告 ready 或退出，期间持续回收记账（含级联）。
 * 超时返回 false，调用方按「init/start 楔死」记账并关停该节点。 */
static bool settle_node_ready(StartLedger* led, uint64_t start_us,
                              int duration, NodeDesc* nd,
                              uint64_t deadline_us, bool* required_died) {
    while (g_running && nd->pid > 0 && !nd->reaped) {
        if (poll_node_ready(nd)) return true;
        bool died = false;
        reap_exited_children(led, start_us, duration, &died);
        if (died) *required_died = true;
        if (nd->reaped) break;
        if (clock_now_monotonic_wall_us() >= deadline_us) break;
        usleep(20000);
    }
    return poll_node_ready(nd);
}

/* settle 超时裁决：节点存活但未报告 ready = init/start 楔死或慢到
 * 超界，记失败并 SIGTERM 其进程组（监护/关停升级 SIGKILL）。 */
static void fail_unready_node(StartLedger* led, NodeDesc* nd,
                              int settle_sec, bool* required_died) {
    char why[192];
    snprintf(why, sizeof(why),
             "did not report start-ready within %ds "
             "(init/start wedged or too slow)", settle_sec);
    nd->failed = true;
    ledger_fail(led, nd, why);
    if (!nd->optional) *required_died = true;
    if (nd->pid > 0 && !nd->reaped) {
        kill_node_group(nd, SIGTERM);
        (void)signal_tracked_descendants((int)(nd - g_nodes),
                                         SIGTERM, false);
        nd->term_sent_us = clock_now_monotonic_wall_us();
    }
    cascade_dependents(led, required_died);
}
#endif

static int run_multi_process_mode(int duration, int stagger_ms,
                                  const char* self_exe, const char* config_path,
                                  ReplayConfig* replay,
                                  MessageBus* replay_bus,
                                  Transport* replay_transport) {
#if defined(_WIN32)
    (void)duration; (void)stagger_ms; (void)self_exe; (void)config_path;
    (void)replay; (void)replay_bus; (void)replay_transport;
    LOG_WARN("launcher", "--multi is not supported on native Windows; use single-process mode");
    return 1;
#else
    LOG_INFO("launcher", "mode: multi-process (fork+exec flow_node_host)");
    /* registry 是进程内的：multi 模式各节点子进程各一份，launcher
     * 这份是空的，启动 bridge 只会回空表冒充可用——明确不启动并
     * 点名，flowctl param 在 multi 下不可用（单进程模式才有）。 */
    LOG_WARN("launcher", "param bridge unavailable in --multi mode "
                         "(per-process registries; use single-process "
                         "dlopen mode for flowctl param tuning)");
    /* subreaper：孤儿后代改挂 launcher，关停/归零时扫得到；
     * 设置失败置监督降级标志非零收尾（ensure_subreaper）。 */
    ensure_subreaper("multi");
    /* env 超时启动时解析一次并缓存（非法值只 WARN 一次）。 */
    (void)shutdown_timeout_sec();
    (void)duration_grace_sec();
    (void)start_settle_sec_cached();
    StartLedger led = {0};
    int started = 0;
    int eligible = 0;
    int attempted_spawn = 0;
    bool interrupted = false;
    uint64_t start_us = clock_now_monotonic_wall_us();
    for (int i = 0; i < g_node_count; i++)
        if (g_nodes[i].auto_start && !g_nodes[i].replay_disabled) eligible++;

    for (int i = 0; i < g_node_count; i++) {
        if (!g_running) { interrupted = true; break; }
        NodeDesc* nd = &g_nodes[i];
        if (nd->replay_disabled) {
            node_lifecycle_transition(nd, LC_REPLAY_DISABLED, "replay");
            LOG_INFO("launcher", "[%d/%d] skipped %-16s  (replay-supplied source)",
                     i + 1, g_node_count, nd->name);
            continue;
        }
        if (!nd->auto_start) {
            node_lifecycle_transition(nd, LC_PARKED, "auto_start=false");
            LOG_INFO("launcher", "[%d/%d] skipped %-16s  (auto_start=false)",
                     i + 1, g_node_count, nd->name);
            continue;
        }
        if (nd->failed) continue;  /* 已被级联记账，不再拉起 */
        /* spawn 前有界 settle 依赖：等每个依赖报告 init+start 成功
         * 或退出。可选依赖慢失败（teardown 慢于 stagger）时快照式
         * reap 看不到死亡，必需依赖者照常拉起——settle 把判定从
         * 快照升级为有界确认（⑥ R3 可靠性席 H2）。 */
        bool dep_died = false;
        reap_exited_children(&led, start_us, duration, &dep_died);
        if (dep_died) break;
        if (nd->failed) continue;  /* settle 前级联已记账 */
        for (int d = 0; d < nd->depends_count && g_running; d++) {
            int dep_idx = find_node_index(nd->depends[d]);
            if (dep_idx < 0) continue;
            NodeDesc* dep = &g_nodes[dep_idx];
            if (dep->pid <= 0 || dep->reaped || dep->failed) continue;
            int settle_sec = start_settle_sec_cached();
            uint64_t dl = clock_now_monotonic_wall_us() +
                          (uint64_t)settle_sec * 1000000ULL;
            if (!settle_node_ready(&led, start_us, duration, dep, dl,
                                   &dep_died) &&
                g_running && !dep->reaped && !dep->failed)
                fail_unready_node(&led, dep, settle_sec, &dep_died);
            if (dep_died) break;
        }
        if (!g_running) { interrupted = true; break; }
        if (dep_died) break;
        if (nd->failed) continue;
        const char* bad_dep = failed_dependency(nd);
        if (bad_dep) {
            char why[160];
            snprintf(why, sizeof(why), "dependency '%s' failed to launch",
                     bad_dep);
            nd->failed = true;
            ledger_fail(&led, nd, why);
            continue;
        }
        if (!nd->library[0]) {
            nd->failed = true;
            ledger_fail(&led, nd, "no library_path configured");
            continue;
        }
        attempted_spawn++;
        nd->pid = launch_node_process(nd, self_exe, config_path, duration);
        if (nd->pid > 0) {
            node_lifecycle_transition(nd, LC_SPAWNED, "fork+exec");
            started++;
            LOG_INFO("launcher", "[%d/%d] started %-16s  pid=%d", i+1, g_node_count, nd->name, (int)nd->pid);
        } else {
            nd->failed = true;
            ledger_fail(&led, nd, "fork/exec of flow_node_host failed");
        }
        usleep((unsigned)stagger_ms * 1000);
    }

    /* 摘要前 settle 全部已 spawn 节点：等 ready 回执或退出。慢失败
     * 的唯一可选节点此前摘要时 alive=1 报 all started、随后死亡
     * 退 0；init/start 楔死节点此前靠 pid 存活冒充 started。
     * settle 超时记失败并关停该节点（⑥ R3）。 */
    bool required_died = false;
    reap_exited_children(&led, start_us, duration, &required_died);
    if (g_running && !required_died) {
        int settle_sec = start_settle_sec_cached();
        uint64_t dl = clock_now_monotonic_wall_us() +
                      (uint64_t)settle_sec * 1000000ULL;
        for (int i = 0; i < g_node_count && g_running; i++) {
            NodeDesc* nd = &g_nodes[i];
            if (nd->pid <= 0 || nd->reaped || nd->failed) continue;
            if (!settle_node_ready(&led, start_us, duration, nd, dl,
                                   &required_died) &&
                g_running && !nd->reaped && !nd->failed)
                fail_unready_node(&led, nd, settle_sec, &required_died);
            if (required_died) break;
        }
    }
    if (!g_running && attempted_spawn > 0 && !required_died &&
        led.required_failed == 0) {
        /* settle 期间被打断：摘要未打，不报 partial pipeline started。
         * 但若全部节点已 ready 且 duration 已到属正常收尾，交给
         * 下面的零运行/完成判定，不误报中断。 */
        bool all_ready = true;
        for (int i = 0; i < g_node_count; i++)
            if (g_nodes[i].pid > 0 && !g_nodes[i].reaped &&
                !g_nodes[i].ready)
                all_ready = false;
        if (!all_ready) interrupted = true;
    }
    if (interrupted && attempted_spawn < eligible) {
        LOG_ERROR("launcher", "interrupted during startup (%d/%d node(s) "
                  "attempted) — not reporting a partial pipeline as started",
                  attempted_spawn, eligible);
        shutdown_children(&led);
        (void)lifecycle_audit("multi");
        return ERR_INTERNAL;
    }
    if (interrupted) {
        LOG_ERROR("launcher", "interrupted during startup settle — "
                  "not reporting a partial pipeline as started");
        shutdown_children(&led);
        (void)lifecycle_audit("multi");
        return ERR_INTERNAL;
    }
    if (led.required_failed > 0) {
        LOG_ERROR("launcher",
                  "startup contract violated: %d required node(s) failed "
                  "to launch [%s] — shutting down the rest",
                  led.required_failed, led.required_names);
        shutdown_children(&led);
        (void)lifecycle_audit("multi");
        return ERR_INTERNAL;
    }
    /* 摘要计数与真实存活对账：started 含已死的可选子进程，此前
     * 全部可选子进程 init 即死也报 running 退 0。 */
    int alive_now = 0;
    for (int i = 0; i < g_node_count; i++)
        if (g_nodes[i].pid > 0 && !g_nodes[i].reaped && !g_nodes[i].failed)
            alive_now++;
    if (alive_now == 0 && !(replay && replay->enabled)) {
        double elapsed =
            (double)(clock_now_monotonic_wall_us() - start_us) / 1e6;
        bool completed = duration > 0 &&
            elapsed >= (double)duration - (duration >= 10 ? 1.0 : 0.2);
        shutdown_children(&led);  /* 收残留进程组/后代/楔死可选节点 */
        if (completed && led.required_failed == 0 &&
            !g_orphan_sigkill_unattributed &&
            !g_descendant_abandoned && !g_supervision_degraded) {
            LOG_INFO("launcher",
                     "all node process(es) completed during startup "
                     "settle (%.1fs)", elapsed);
            return lifecycle_audit("multi") ? 0 : ERR_INTERNAL;
        }
        LOG_ERROR("launcher",
                  "0 node process(es) running (%d configured, %d started, "
                  "%d optional failed [%s]) — refusing to idle as if running",
                  g_node_count, started, led.optional_failed,
                  led.optional_names);
        (void)lifecycle_audit("multi");
        return ERR_NOT_FOUND;
    }
    int ready_now = 0;
    for (int i = 0; i < g_node_count; i++)
        if (g_nodes[i].ready) ready_now++;
    if (led.optional_failed > 0)
        LOG_WARN("launcher", "DEGRADED: %d optional node(s) failed [%s]; "
                 "%d node process(es) running (%d reported ready, %ds)",
                 led.optional_failed, led.optional_names, alive_now,
                 ready_now, duration);
    else
        LOG_INFO("launcher", "all nodes started (%d reported ready, "
                 "%d still running, %ds) — dashboard: http://localhost:8800",
                 ready_now, alive_now, duration);

    int run_rc = 0;
    if (replay && replay->enabled && replay_bus && replay_transport && g_running) {
        usleep(300000);  /* let subscriber hosts finish transport_subscribe() */
        int replay_rc = run_replay(replay, true, replay_bus, replay_transport, duration);
        if (replay_rc != ERR_OK) {
            LOG_WARN("launcher", "multi-process replay exited with %s", err_str(replay_rc));
            run_rc = replay_rc;
        }
        g_running = 0;
    }

    /* 监护循环：回收子进程并解码 status。此前 waitpid 回收后 status
     * 直接丢弃，子进程全崩/全 fork 失败仍 return 0。必需子进程异常
     * 退出（非零码/信号/提前退出）→ 关停其余节点并非零退出点名；
     * 可选子进程异常退出 → 降级继续。duration 到期后子进程以 0
     * 退出是正常收尾。 */
    /* duration 截止由 launcher 强制：子进程楔死在 stop/init/start 时
     * host 不会自退，此前监护循环永久等、SIGKILL 升级不可达。
     * 宽限覆盖 host 自身 duration 计时起点晚于 launcher 的 stagger/
     * init 时间（FLOW_LAUNCHER_DURATION_GRACE_SEC 可调，缺省 5s）。 */
    uint64_t deadline_us = 0;
    if (duration > 0 && !(replay && replay->enabled)) {
        int grace_sec = duration_grace_sec();
        /* host 的 duration 从各自 fork 后起算，最后一个节点晚
         * stagger*eligible 才退出，截止必须把这段算进去，否则健康
         * pipeline 也会被误报 forcing shutdown。 */
        deadline_us = start_us +
                      (uint64_t)(duration + grace_sec) * 1000000ULL +
                      (uint64_t)stagger_ms * (uint64_t)eligible * 1000ULL;
    }
    /* forcing 后节点接 SIGTERM 干净退出算成功（launcher 强制关停
     * 本身是契约动作），但被 SIGKILL/异常 status 记账后非零；
     * 口径明说，不把 deadline 误读为硬失败门（⑥ R3 架构席 G3）。 */
    while (g_running) {
        bool died = false;
        int n = reap_exited_children(&led, start_us, duration, &died);
        if (died) {
            LOG_ERROR("launcher",
                      "required node died [%s] — shutting down pipeline",
                      led.required_names);
            run_rc = ERR_INTERNAL;
            break;
        }
        /* 后代登记周期扫 + 孤儿后代 SIGTERM：setsid 脱组者靠
         * subreaper 收养与登记逐个回收，不等关停（R4）。 */
        record_descendants(false);
        reap_adopted_zombies();
        (void)signal_tracked_descendants(-2, SIGTERM, true);
        if (adopted_untracked_live())
            (void)signal_adopted_children(SIGTERM);
        /* 升级：级联已 SIGTERM 的可选依赖者/残留进程组/孤儿后代
         * 超时未退 → SIGKILL，不让楔死者整轮挂着。 */
        uint64_t now_us = clock_now_monotonic_wall_us();
        int shutdown_sec = shutdown_timeout_sec();
        escalate_orphaned_descendants(&led, shutdown_sec);
        for (int i = 0; i < g_node_count; i++) {
            NodeDesc* nd = &g_nodes[i];
            if (nd->pid <= 0) continue;
            if (!nd->reaped && nd->failed && nd->term_sent_us &&
                now_us - nd->term_sent_us >=
                    (uint64_t)shutdown_sec * 1000000ULL) {
                LOG_WARN("launcher",
                         "node '%s' ignored cascade SIGTERM for %ds "
                         "— SIGKILL", nd->name, shutdown_sec);
                kill_node_group(nd, SIGKILL);
                nd->term_sent_us = now_us;
            }
            if (nd->reaped && nd->orphan_term_us &&
                now_us - nd->orphan_term_us >=
                    (uint64_t)shutdown_sec * 1000000ULL &&
                node_group_exists(nd)) {
                char why[192];
                snprintf(why, sizeof(why),
                         "process group remained %ds after leader "
                         "exit (grandchildren ignored SIGTERM) "
                         "— SIGKILL", shutdown_sec);
                nd->failed = true;
                ledger_fail(&led, nd, why);
                kill_node_group(nd, SIGKILL);
                (void)signal_tracked_descendants(i, SIGKILL, true);
                nd->orphan_term_us = now_us;
            }
        }
        if (led.required_failed > 0) {
            /* 必需节点残留组/后代升级记账后立即关停全队，不等
             * duration 到期才非零退出（⑥ R3 架构席 G3）。 */
            LOG_ERROR("launcher",
                      "required node orphan cleanup failed [%s] — "
                      "shutting down pipeline", led.required_names);
            run_rc = ERR_INTERNAL;
            break;
        }
        int alive = 0;
        for (int i = 0; i < g_node_count; i++)
            if (g_nodes[i].pid > 0 && !g_nodes[i].reaped &&
                !g_nodes[i].failed)
                alive++;
        if (alive == 0) {
            /* 运行中归零：摘要时有节点在跑，duration 未到全部死亡
             * （含全可选慢失败）不得退 0。此前 alive=0 直接 break
             * 且 run_rc=0（⑥ R3 架构席 G1/可靠性席 H2）。 */
            double elapsed =
                (double)(clock_now_monotonic_wall_us() - start_us) / 1e6;
            bool completed = duration > 0 &&
                elapsed >= (double)duration -
                               (duration >= 10 ? 1.0 : 0.2);
            if (!completed && !(replay && replay->enabled)) {
                LOG_ERROR("launcher",
                          "0 node process(es) running after %.1fs "
                          "(duration=%ds, %d optional failed [%s]) — "
                          "pipeline died out, not a clean run",
                          elapsed, duration, led.optional_failed,
                          led.optional_names);
                if (run_rc == 0) run_rc = ERR_NOT_FOUND;
            }
            break;
        }
        if (deadline_us && clock_now_monotonic_wall_us() >= deadline_us) {
            LOG_WARN("launcher",
                     "duration %ds + grace expired with %d node process(es) "
                     "still alive — forcing shutdown (wedged stop/init?)",
                     duration, alive);
            break;
        }
        if (n == 0) usleep(100000);
    }

    int killed = shutdown_children(&led);
    if (killed > 0 && led.required_failed > 0 && run_rc == 0)
        run_rc = ERR_TIMEOUT;
    if (led.required_failed > 0 && run_rc == 0)
        run_rc = ERR_INTERNAL;
    if (g_orphan_sigkill_unattributed && run_rc == 0)
        run_rc = ERR_INTERNAL;
    if ((g_descendant_abandoned || g_supervision_degraded) &&
        run_rc == 0) {
        LOG_ERROR("launcher",
                  "descendant supervision degraded/abandoned — "
                  "not reporting a clean shutdown");
        run_rc = ERR_INTERNAL;
    }
    if (led.optional_failed > 0 && run_rc == 0)
        LOG_WARN("launcher", "DEGRADED shutdown: optional node(s) failed [%s]",
                 led.optional_names);
    if (!lifecycle_audit("multi") && run_rc == 0)
        run_rc = ERR_INTERNAL;
    return run_rc;
#endif
}

/* ── main ────────────────────────────────────────────────── */

int main(int argc, char** argv) {
    fp_env_init();  /* FTZ/DAZ：防 denormal 进 JSON 触发 glibc strtod 断言 */

#ifndef _WIN32
    /* OpenMP 池线程等待策略（2026-12-21 合并波实测）：bev 节点
     * 10Hz、CNN forward 约 3.8ms，duty 本应约 4%；libgomp 默认
     * 自旋等待让 8 个池线程帧间常驻 R 态烧约 5 核，单进程管线
     * 把 planning/control/fusion 一起饿死（场景 drops/定位降级/
     * 均速塌陷，workers=2 即 load 约 20）。帧间隔 100ms 远超
     * 自旋收益，默认被动等待。必须在 dlopen 任何 OpenMP 插件
     * 之前 setenv：运行时在加载时解析 env，插件构造器里再设
     * 已太晚（实测仍自旋）；launcher 本身不链 libgomp，此处
     * 是全进程最早可控点。用户显式设了任一等待 env 则尊重。 */
    if (!getenv("GOMP_SPINCOUNT") && !getenv("OMP_WAIT_POLICY") &&
        !getenv("KMP_BLOCKTIME")) {
        setenv("GOMP_SPINCOUNT", "0", 0);
        setenv("OMP_WAIT_POLICY", "PASSIVE", 0);
        setenv("KMP_BLOCKTIME", "0", 0);
    }
#endif

    /* ── L3-P2 故障注入（env 驱动，默认关闭）────────────────────────
     * 在节点注册/发布之前初始化，使规则表随后只读。
     * 规格见 include/fault_inject.h：<topic>:<after_ms>[:<duration_ms>]，分号分隔。 */
    fault_inject_init(getenv("FLOW_FAULT_INJECT"), clock_now_us());

    const char* config_path = "config/pipeline.json";
    const char* bag_path    = NULL;
    ReplayConfig replay = {
        .speed = 1.0,
    };
    int duration = 0;
    int multi_mode = 0;
    ClockMode clock_mode = CLOCK_MODE_SOFT_RT;
    uint64_t step_us = 50000ULL;
    uint64_t sim_seed = 0ULL;
    uint64_t lockstep_ticks = 0ULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) duration = atoi(argv[++i]);
        else if (strcmp(argv[i], "--bag") == 0 && i + 1 < argc) bag_path = argv[++i];
        else if (strcmp(argv[i], "--clock-mode") == 0 && i + 1 < argc) {
            const char* m = argv[++i];
            if (strcmp(m, "soft-rt") == 0) clock_mode = CLOCK_MODE_SOFT_RT;
            else if (strcmp(m, "fast-time") == 0) clock_mode = CLOCK_MODE_FAST_TIME;
            else if (strcmp(m, "lock-step") == 0) clock_mode = CLOCK_MODE_LOCK_STEP;
            else {
                fprintf(stderr, "invalid --clock-mode: %s (expected soft-rt|fast-time|lock-step)\n", m);
                return 1;
            }
        }
        else if (strcmp(argv[i], "--step-us") == 0 && i + 1 < argc) {
            step_us = strtoull(argv[++i], NULL, 10);
        }
        else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            sim_seed = strtoull(argv[++i], NULL, 10);
        }
        else if (strcmp(argv[i], "--lockstep-ticks") == 0 && i + 1 < argc) {
            lockstep_ticks = strtoull(argv[++i], NULL, 10);
        }
        else if (strcmp(argv[i], "--replay-bag") == 0 && i + 1 < argc) {
            replay.bag_path = argv[++i];
            replay.enabled = true;
        }
        else if (strcmp(argv[i], "--replay-rate") == 0 && i + 1 < argc) {
            if (parse_nonnegative_double(argv[++i], &replay.speed) != ERR_OK) {
                fprintf(stderr, "invalid --replay-rate: %s\n", argv[i]);
                return 1;
            }
        }
        else if (strcmp(argv[i], "--replay-topic") == 0 && i + 1 < argc) replay.topic_filter = argv[++i];
        else if (strcmp(argv[i], "--replay-start") == 0 && i + 1 < argc) {
            double seconds = 0.0;
            if (parse_nonnegative_double(argv[++i], &seconds) != ERR_OK ||
                seconds_to_us(seconds, &replay.start_offset_us) != ERR_OK) {
                fprintf(stderr, "invalid --replay-start: %s\n", argv[i]);
                return 1;
            }
        }
        else if (strcmp(argv[i], "--replay-end") == 0 && i + 1 < argc) {
            double seconds = 0.0;
            if (parse_nonnegative_double(argv[++i], &seconds) != ERR_OK ||
                seconds_to_us(seconds, &replay.end_offset_us) != ERR_OK) {
                fprintf(stderr, "invalid --replay-end: %s\n", argv[i]);
                return 1;
            }
        }
        else if (strcmp(argv[i], "--replay-loop") == 0) replay.loop = true;
        else if (strcmp(argv[i], "--replay-allow-legacy") == 0)
            replay.allow_legacy = true;
        else if (strcmp(argv[i], "--multi") == 0) multi_mode = 1;
        else if (argv[i][0] != '-') config_path = argv[i];
    }

    if (lockstep_ticks > 0 && clock_mode != CLOCK_MODE_LOCK_STEP) {
        fprintf(stderr,
                "--lockstep-ticks requires --clock-mode lock-step\n");
        return 1;
    }
    if (bag_path && replay.enabled) {
        fprintf(stderr, "--bag recording and --replay-bag are mutually exclusive\n");
        return 1;
    }
    if (replay.enabled && replay.end_offset_us > 0 &&
        replay.end_offset_us < replay.start_offset_us) {
        fprintf(stderr, "--replay-end must be >= --replay-start\n");
        return 1;
    }

    /* 按模块名写独立日志文件：launcher → /tmp/flow_logs/launcher.log
     * 单进程模式(dlopen)下各节点通过 log_set_module_dir 写入
     * /tmp/flow_logs/{module}.log。多进程模式下每个 flow_node_host
     * 各自写独立日志文件。环境变量 FLOW_LOG_DIR 可覆盖日志目录。 */
    const char* log_dir = getenv("FLOW_LOG_DIR");
    if (!log_dir || !log_dir[0]) log_dir = "/tmp/flow_logs";
    mkdir(log_dir, 0755);
    char launcher_log[320];
    snprintf(launcher_log, sizeof(launcher_log), "%s/launcher.log", log_dir);
    log_init(LOG_INFO, launcher_log);

    /* 单进程模式：设置模块目录，各节点 LOG_* 自动写入 {module}.log */
    if (!multi_mode) {
        log_set_module_dir(log_dir);
    }

    crash_handler_install();

#if defined(_WIN32)
    LOG_INFO("launcher", "FlowEngine Launcher v2");
    LOG_INFO("launcher", "config: %s", config_path);
    LOG_INFO("launcher", "mode: %s", multi_mode ? "multi-process (fork+exec)" : "single-process (dlopen)");
    LOG_INFO("launcher", "duration: %ds", duration);
#else
    LOG_INFO("launcher", "╔══════════════════════════════════════════╗");
    LOG_INFO("launcher", "║  FlowEngine Launcher v2                  ║");
    LOG_INFO("launcher", "║  config:   %-29s ║", config_path);
    LOG_INFO("launcher", "║  mode:     %-29s ║", multi_mode ? "multi-process (fork+exec)" : "single-process (dlopen)");
    LOG_INFO("launcher", "║  duration: %-29ds ║", duration);
    LOG_INFO("launcher", "╚══════════════════════════════════════════╝");
#endif

    int stagger_ms = 300;
    if (parse_pipeline(config_path, &stagger_ms) <= 0) {
        LOG_ERROR("launcher", "no usable nodes in %s (see errors above)", config_path);
        log_shutdown(); return 1;
    }
    if (replay.enabled) {
        char error[512] = {0};
        int rc = prepare_replay_nodes(&replay, error, sizeof(error));
        if (rc != ERR_OK) {
            LOG_WARN("launcher", "replay setup failed: %s", error[0] ? error : err_str(rc));
            replay_close_reader(&replay);
            log_shutdown();
            return 1;
        }
        LOG_INFO("launcher", "replay prepared: %d bag topic(s) selected", replay.selected_topic_count);
    }

    signal(SIGINT, sig_handler); signal(SIGTERM, sig_handler);

    if (clock_mode != CLOCK_MODE_SOFT_RT || sim_seed != 0ULL) {
        char shm_name[64];
        snprintf(shm_name, sizeof(shm_name), "/flowengine_clock_%d", (int)getpid());
        if (clock_attach_shm(shm_name, true) != 0) {
            /* Fail-closed：此前 SHM 创建失败静默继续，节点拿不到
             * 共享时钟却照跑 lock-step（假同步）。显式失败退出。 */
            LOG_ERROR("launcher",
                      "clock SHM %s create failed — refusing to run "
                      "%s without shared clock",
                      shm_name, clock_mode_name(clock_mode));
            log_shutdown();
            return 1;
        }
#if !defined(_WIN32)
        setenv("FLOW_CLOCK_SHM", shm_name, 1);
#endif
        clock_set_step_us(step_us);
        clock_set_seed(sim_seed);
        clock_set_sim_time(0);
        clock_set_mode(clock_mode);
        if (clock_mode == CLOCK_MODE_LOCK_STEP) {
            /* 期望参与方按 pipeline 核对：会 clock_lockstep_init 的
             * 节点（perception/fusion/planning/behavior_planner/
             * control/monitor/sensor_model）。未到齐屏障不推进（fail-closed），
             * 不再靠"谁注册了算谁"假同步。 */
            static const char* kLockstepNodes[] = {
                "perception", "fusion", "planning",
                "behavior_planner", "control", "monitor",
                "sensor_model",
            };
            uint32_t expected = 0;
            for (int i = 0; i < g_node_count; i++) {
                if (!g_nodes[i].auto_start) continue;
                for (size_t k = 0;
                     k < sizeof(kLockstepNodes) / sizeof(kLockstepNodes[0]);
                     k++) {
                    if (strcmp(g_nodes[i].name, kLockstepNodes[k]) == 0) {
                        expected++;
                        break;
                    }
                }
            }
            clock_barrier_set_expected(expected);
            LOG_INFO("launcher",
                     "lock-step barrier expected participants=%u",
                     expected);
            if (lockstep_ticks > 0) {
                char ticks_str[32];
                snprintf(ticks_str, sizeof(ticks_str), "%llu",
                         (unsigned long long)lockstep_ticks);
#if !defined(_WIN32)
                setenv("FLOW_LOCKSTEP_TICKS", ticks_str, 1);
#endif
                LOG_INFO("launcher", "lock-step tick budget=%llu",
                         (unsigned long long)lockstep_ticks);
            }
        }
        LOG_INFO("launcher", "clock_mode=%s step_us=%llu seed=%llu rt_latency_valid=%s",
                 clock_mode_name(clock_mode),
                 (unsigned long long)step_us,
                 (unsigned long long)sim_seed,
                 clock_rt_latency_valid() ? "true" : "false");
        if (!clock_rt_latency_valid()) {
            LOG_WARN("launcher", "non-realtime clock mode (%s): response latency metrics are NOT valid for RT claims",
                     clock_mode_name(clock_mode));
        }
    }

    int nodes_rc = 0;
    if (multi_mode) {
#if !defined(_WIN32)
        signal(SIGCHLD, SIG_DFL);
#endif
        MessageBus* replay_bus = NULL;
        Transport* replay_transport = NULL;
        if (replay.enabled) {
            replay_bus = message_bus_create("launcher_replay_ipc");
            replay_transport = replay_bus ? transport_create(replay_bus, NULL, TRANSPORT_IPC) : NULL;
            if (!replay_bus || !replay_transport || transport_start(replay_transport) != ERR_OK) {
                LOG_WARN("launcher", "failed to initialize IPC replay injector");
                if (replay_transport) transport_destroy(replay_transport);
                if (replay_bus) message_bus_destroy(replay_bus);
                replay_close_reader(&replay);
                log_shutdown();
                return 1;
            }
            BagReader* replay_reader = replay_open_reader(&replay);
            if (!replay_reader ||
                advertise_replay_topics(replay_transport, replay_reader,
                                        replay.selected_topics,
                                        replay.selected_topic_count) != ERR_OK) {
                LOG_WARN("launcher", "failed to pre-advertise replay IPC topics");
                replay_close_reader(&replay);
                transport_stop(replay_transport);
                transport_destroy(replay_transport);
                message_bus_destroy(replay_bus);
                log_shutdown();
                return 1;
            }
        }

        /* 退出码必须传播：此前 multi 模式返回值被丢弃，子进程全崩
         * launcher 仍退 0（启动成败契约，⑥ 第一刀）。 */
        nodes_rc = run_multi_process_mode(duration, stagger_ms, argv[0], config_path,
                               &replay, replay_bus, replay_transport);
        if (replay_transport) {
            transport_stop(replay_transport);
            transport_destroy(replay_transport);
        }
        if (replay_bus) message_bus_destroy(replay_bus);
    } else {
        /* dlopen 模式: 需要初始化基础设施 */
        adas_msgs_register_all();

        /* 注册 pipeline 节点到 flow_registry */
        for (int i = 0; i < g_node_count; i++) {
            NodeDesc* nd = &g_nodes[i];
            /* 构建 NULL 结尾的 inputs/outputs 数组 */
            const char* inputs[MAX_TOPICS_PER_NODE + 1];
            const char* outputs[MAX_TOPICS_PER_NODE + 1];
            int ni = nd->input_count < MAX_TOPICS_PER_NODE ? nd->input_count : MAX_TOPICS_PER_NODE;
            int no = nd->output_count < MAX_TOPICS_PER_NODE ? nd->output_count : MAX_TOPICS_PER_NODE;
            for (int j = 0; j < ni; j++) inputs[j] = nd->inputs[j];
            inputs[ni] = NULL;
            for (int j = 0; j < no; j++) outputs[j] = nd->outputs[j];
            outputs[no] = NULL;
            int reg_rc = flow_registry_register_task(
                nd->name, nd->name, nd->library,
                ni > 0 ? inputs : NULL, no > 0 ? outputs : NULL, NULL);
            if (reg_rc != 0)
                LOG_ERROR("launcher",
                          "registry: task '%s' registration failed rc=%d "
                          "(inputs=%d outputs=%d) — node missing from "
                          "registry/topology", nd->name, reg_rc, ni, no);
            /* 注册 input/output topics */
            for (int j = 0; j < ni; j++) {
                flow_registry_register_topic(nd->inputs[j], 0, NULL);
            }
            for (int j = 0; j < no; j++) {
                flow_registry_register_topic(nd->outputs[j], 0, NULL);
            }
            /* 注册 plugin: 关联此节点的 task name */
            const char* tasks[2] = { nd->name, NULL };
            flow_registry_register_plugin(nd->name, nd->library, tasks, NULL);
        }
        LOG_INFO("launcher", "registry: %d total entries", flow_registry_total_count());

        MessageBus* bus       = message_bus_create("launcher_bus");

        /* Bag recording (optional: --bag /path/to/output.bag) */
        BagWriter* bag_writer = NULL;
        if (bag_path) {
            bag_writer = bag_writer_open(bag_path);
            if (bag_writer) {
                bag_writer_attach(bag_writer, bus);
                LOG_INFO("launcher", "bag recording: %s", bag_path);
            }
        }

        /* 从配置加载 QoS 与调度器模式并应用 */
        int cfg_sched_mode = SCHEDULER_MODE_CHOREO;  /* 无配置时保持历史默认 */
        LauncherConfig* qos_cfg = config_load(config_path);
        if (qos_cfg) {
            cfg_sched_mode = qos_cfg->scheduler.mode;  /* 0=classic 1=choreo */
            int qos_count = 0;
            for (int i = 0; i < qos_cfg->process_count; i++) {
                ProcessConfig* pc = &qos_cfg->processes[i];
                for (int k = 0; k < pc->publish_count; k++) {
                    TopicDecl* td = &pc->publish[k];
                    if (td->qos_depth > 0 || td->qos_policy[0]) {
                        TopicQos tq = {0};
                        tq.depth       = (uint32_t)(td->qos_depth > 0 ? td->qos_depth : 8);
                        tq.policy      = strcmp(td->qos_policy, "block") == 0 ? QOS_BLOCK :
                                         strcmp(td->qos_policy, "drop_latest") == 0 ? QOS_DROP_LATEST :
                                         QOS_DROP_OLDEST;
                        tq.reliability = strcmp(td->qos_reliability, "reliable") == 0 ? QOS_RELIABLE : QOS_BEST_EFFORT;
                        tq.deadline_ms = (uint32_t)(td->qos_deadline_ms > 0 ? td->qos_deadline_ms : 0);
                        tq.lifespan_ms = (uint32_t)(td->qos_lifespan_ms > 0 ? td->qos_lifespan_ms : 0);
                        message_bus_set_topic_qos(bus, td->topic, &tq);
                        qos_count++;
                    }
                }
            }
            if (qos_count > 0)
                LOG_INFO("launcher", "QoS applied to %d topics", qos_count);
            config_free(qos_cfg);
        }

        DiscoveryManager* discovery = discovery_create("flow_launcher",
            CAP_PUBLISHER | CAP_SUBSCRIBER | CAP_FUSION);
        if (!discovery) {
            /* create 失败贯穿（R14）：FLOW_NET_AUTH_PSK 非法
             * 等 fail-closed 拒绝不得带 NULL 继续启动整条
             * pipeline 假装在跑。 */
            LOG_ERROR("launcher",
                      "discovery_create failed; refusing to start");
            if (bag_writer) bag_writer_close(bag_writer);
            message_bus_destroy(bus);
            clock_detach_shm();
            log_shutdown();
            return 1;
        }
        discovery_start(discovery);
        /* TRANSPORT_LOCAL: 单进程内节点共享本地总线，不需要 TCP/IPC */
        Transport*        transport = transport_create(bus, discovery, TRANSPORT_LOCAL);
        transport_start(transport);
        SchedulerConfig   scfg      = SCHEDULER_CONFIG_DEFAULT;
        scfg.mode                  = (SchedulerMode)cfg_sched_mode;  /* 读配置，不再写死 */
        LOG_INFO("launcher", "scheduler mode: %s",
                 scfg.mode == SCHEDULER_MODE_CHOREO ? "choreo" : "classic");
        Scheduler*        scheduler = scheduler_create(&scfg);
        scheduler_set_choreo_bus(scheduler, bus);
        scheduler_start(scheduler);

        nodes_rc = run_dlopen_mode(duration, stagger_ms, bus, transport, discovery, scheduler, &replay);

        LOG_INFO("launcher", "stopping scheduler...");
        /* scheduler_destroy 延后到 message_bus_destroy 之后：
         * dispatch 线程停净前释放 choreo ctx 会让在途回调读已
         * 释放内存（ASAN --multi 实测同型 UAF）。 */
        scheduler_stop(scheduler);

        /* 先停调度（节点不再发布）再 close bag，避免在途回调与 close
         * 竞态；close 返回值+三计数必须查，丢失不许报 saved。 */
        if (bag_writer) {
            BagWriterStats bag_stats;
            int bag_rc = bag_writer_close_with_stats(bag_writer, &bag_stats);
            if (bag_rc == 0) {
                LOG_INFO("launcher", "bag saved: %s (%" PRIu64 " records)",
                         bag_path, bag_stats.written);
            } else {
                LOG_ERROR("launcher",
                          "bag INCOMPLETE: %s rc=%d enqueued=%" PRIu64
                          " written=%" PRIu64 " dropped=%" PRIu64
                          " index_overflow=%" PRIu64,
                          bag_path, bag_rc, bag_stats.enqueued,
                          bag_stats.written, bag_stats.dropped,
                          bag_stats.index_overflow_records);
                if (nodes_rc == 0) nodes_rc = bag_rc;
            }
            bag_writer = NULL;
        }
        LOG_INFO("launcher", "stopping transport...");
        transport_stop(transport);  transport_destroy(transport);
        LOG_INFO("launcher", "stopping discovery...");
        discovery_stop(discovery);  discovery_destroy(discovery);
        LOG_INFO("launcher", "destroying message bus...");
        message_bus_destroy(bus);
        LOG_INFO("launcher", "message bus destroyed");
        scheduler_destroy(scheduler);

        /* dlclose 必须在 message_bus_destroy 之后：dispatch 线程已停止，
         * 不会再调用任何节点回调，此时卸载 .so 代码段是安全的。
         * Windows: FreeLibrary 在 C++ 静态析构/残留线程时可能死锁挂起；
         * 进程即将退出，OS 回收映像，跳过显式卸载。 */
#if defined(_WIN32)
        for (int i = 0; i < g_node_count; i++) {
            g_nodes[i].lib_handle = NULL;
        }
        LOG_INFO("launcher", "skip dlclose on Windows (process exit reclaim)");
#else
        for (int i = 0; i < g_node_count; i++) {
            if (g_nodes[i].lib_handle) {
                /* dlclose 前 progression 必须已终结（CLEANED/UNLOADED，
                 * 或必需失败后未尝试的 CONFIGURED 无 handle 不进此路）；
                 * 停在 INITED/STARTED 就 dlclose 是 use-after-unload 面，
                 * 点名且不卸载（进程退出回收），不静默。 */
                if (g_nodes[i].lifecycle != LC_CLEANED &&
                    g_nodes[i].lifecycle != LC_UNLOADED) {
                    LOG_ERROR("launcher",
                              "node '%s' dlclose refused in lifecycle "
                              "%s — leaving library mapped, exit "
                              "will be nonzero",
                              g_nodes[i].name,
                              lifecycle_name(g_nodes[i].lifecycle));
                    g_lifecycle_violation = true;
                } else if (hook_watchdog_dlclose(g_nodes[i].name,
                                                 g_nodes[i].lib_handle)
                           != 0) {
                    /* dlclose rc 进账（⑥ R9 架构席 G2）：helper 已
                     * 点名，收尾失败不得退 0 静默。 */
                    LOG_ERROR("launcher",
                              "node '%s' dlclose failed — exit "
                              "will be nonzero", g_nodes[i].name);
                    g_lifecycle_violation = true;
                }
                g_nodes[i].lib_handle = NULL;
            }
        }
#endif
        LOG_INFO("launcher", "shutdown complete");
    }

    if (g_lifecycle_violation && nodes_rc == 0) nodes_rc = 1;
    /* 看门狗线程创建失败（钩子无保护跑过）进退出码（⑥ R8 G2） */
    if (hook_watchdog_arm_failed() && nodes_rc == 0) nodes_rc = 1;
    replay_close_reader(&replay);
    clock_detach_shm();
    log_shutdown();
    return nodes_rc == 0 ? 0 : 1;
}
