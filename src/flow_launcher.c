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

/* ── 节点描述 ──────────────────────────────────────────────── */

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
    bool        replay_disabled;
} NodeDesc;

static volatile int g_running = 1;
static NodeDesc g_nodes[MAX_NODES];
static int      g_node_count = 0;

static void sig_handler(int sig) { (void)sig; g_running = 0; }

typedef struct {
    const char* bag_path;
    const char* topic_filter;
    double      speed;
    uint64_t    start_offset_us;
    uint64_t    end_offset_us;
    bool        loop;
    bool        enabled;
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
 *     depends 只保证启动顺序，不保证就绪（被依赖者订阅/服务未必已
 *     注册完）；需要就绪语义的节点须自己等 topic/服务，宿主不冒充。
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

static int prepare_replay_nodes(ReplayConfig* replay,
                                char* error, size_t error_size) {
    if (!replay || !replay->enabled) return ERR_OK;
    if (!replay->bag_path) return ERR_INVALID_PARAM;
    replay->selected_topic_count = 0;

    BagReader* reader = bag_reader_open(replay->bag_path);
    if (!reader) {
        snprintf(error, error_size, "cannot open replay bag '%s'", replay->bag_path);
        return ERR_IO;
    }

    char bag_topics[64][64];
    int total_topics = bag_reader_get_topics(reader, bag_topics, 64, NULL);
    bag_reader_close(reader);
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

    BagReader* reader = bag_reader_open(replay->bag_path);
    if (!reader) {
        LOG_WARN("launcher", "replay: cannot open bag '%s'", replay->bag_path);
        return ERR_IO;
    }

    char error[512] = {0};
    int rc = prepare_replay_nodes(replay, error, sizeof(error));
    if (rc != ERR_OK) {
        LOG_WARN("launcher", "replay setup failed: %s", error[0] ? error : err_str(rc));
        bag_reader_close(reader);
        return rc;
    }

    rc = advertise_replay_topics(transport, reader,
                                 replay->selected_topics,
                                 replay->selected_topic_count);
    if (rc != ERR_OK) {
        LOG_WARN("launcher", "replay advertise failed: %s", err_str(rc));
        bag_reader_close(reader);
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

    LOG_INFO("launcher", "replay start: bag=%s rate=%.3fx topic=%s loop=%s mode=%s",
             replay->bag_path, replay->speed,
             replay->topic_filter && replay->topic_filter[0] ? replay->topic_filter : "*",
             replay->loop ? "on" : "off",
             use_ipc ? "ipc" : "local");

    uint64_t played = 0;
    rc = bag_reader_play_with_options(reader, &options, &played);
    if (!use_ipc) clock_set_sim_mode(false);
    bag_reader_close(reader);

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

static void ledger_fail(StartLedger* led, const NodeDesc* nd, const char* why) {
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

    /* 初始化所有节点插件。契约边界明说：dlopen 模式 init/start/stop/
     * cleanup 是同进程同步调用，节点在这些钩子里楔死宿主无看门狗
     * （multi 模式靠进程组 SIGKILL 升级兜底）；钩子必须限时返回。 */
    for (int i = 0; i < g_node_count; i++) {
        if (!g_running) { interrupted = true; break; }
        NodeDesc* nd = &g_nodes[i];
        if (nd->replay_disabled) {
            LOG_INFO("launcher", "[%d/%d] skipped %-16s  (replay-supplied source)",
                     i + 1, g_node_count, nd->name);
            continue;
        }
        if (!nd->auto_start) {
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
            continue;
        }

        NodeGetPluginFn get_fn = (NodeGetPluginFn)dlsym(nd->lib_handle, NODE_PLUGIN_SYMBOL);
        if (!get_fn) {
            char why[384];
            snprintf(why, sizeof(why), "%s: symbol '%s' not found",
                     nd->library, NODE_PLUGIN_SYMBOL);
            nd->failed = true;
            ledger_fail(&led, nd, why);
            dlclose(nd->lib_handle); nd->lib_handle = NULL;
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
            dlclose(nd->lib_handle); nd->lib_handle = NULL;
            continue;
        }
        if (vrc == 1) {
            LOG_WARN("launcher",
                     "%s: plugin declares no ABI version (expected %u) — "
                     "loading as legacy, behavior may be undefined",
                     nd->library, NODE_PLUGIN_API_VERSION);
        }

        if (nd->plugin->name && strcmp(nd->plugin->name, nd->name) != 0)
            LOG_WARN("launcher",
                     "node '%s': plugin reports name '%s' (%s) — possible "
                     "wrong/stale library loaded for this node",
                     nd->name, nd->plugin->name, nd->library);
        int init_rc = nd->plugin->init(bus, transport, discovery, scheduler,
                             nd->params_json[0] ? nd->params_json : NULL);
        if (init_rc != 0) {
            char why[128];
            snprintf(why, sizeof(why), "init() returned %d", init_rc);
            nd->failed = true;
            ledger_fail(&led, nd, why);
            nd->plugin = NULL;
            dlclose(nd->lib_handle); nd->lib_handle = NULL;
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
                g_nodes[i].plugin->cleanup();
                g_nodes[i].plugin = NULL;
            }
        }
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
                    nd->plugin->cleanup();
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
                g_nodes[i].plugin->cleanup();
                g_nodes[i].plugin = NULL;
            }
        }
        return ERR_NOT_FOUND;
    }
    if (loaded == 0 && !(replay && replay->enabled)) {
        LOG_ERROR("launcher",
                  "no node loaded (%d configured, %d attempted) — "
                  "refusing to idle as if running",
                  g_node_count, attempted);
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
                nd->plugin->cleanup();
                nd->plugin = NULL;
            }
            continue;
        }
        int start_rc = nd->plugin->start();
        if (start_rc != 0) {
            char why[128];
            snprintf(why, sizeof(why), "start() returned %d", start_rc);
            nd->failed = true;
            ledger_fail(&led, nd, why);
            if (nd->optional) {
                nd->plugin->stop();
                nd->plugin->cleanup();
                nd->plugin = NULL;
            }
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
            if (g_nodes[i].plugin && g_nodes[i].started) g_nodes[i].plugin->stop();
        sleep(1);
        for (int i = g_node_count - 1; i >= 0; i--) {
            if (g_nodes[i].plugin) {
                g_nodes[i].plugin->cleanup();
                g_nodes[i].plugin = NULL;
            }
        }
        return ERR_INTERNAL;
    }

    if (interrupted) {
        LOG_ERROR("launcher", "interrupted during startup — shutting down "
                  "the %d node(s) already started", count_started_nodes());
        for (int i = g_node_count - 1; i >= 0; i--)
            if (g_nodes[i].plugin && g_nodes[i].started) g_nodes[i].plugin->stop();
        sleep(1);
        for (int i = g_node_count - 1; i >= 0; i--) {
            if (g_nodes[i].plugin) {
                g_nodes[i].plugin->cleanup();
                g_nodes[i].plugin = NULL;
            }
        }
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
                g_nodes[i].plugin->cleanup();
                g_nodes[i].plugin = NULL;
            }
        }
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
            for (int t = 0; t < duration && g_running; t++) sleep(1);
        } else {
            LOG_INFO("launcher", "running indefinitely — press Ctrl+C to stop");
            while (g_running) sleep(1);
        }
    }

    /* 优雅停止 */
    LOG_INFO("launcher", "stopping nodes...");
    /* 先停参数服务：之后 registry 里的值不会再被外部改动，节点可以安心退出。 */
    param_bridge_server_stop(param_srv);
    for (int i = g_node_count - 1; i >= 0; i--) {
        if (g_nodes[i].plugin && g_nodes[i].started) { g_nodes[i].plugin->stop(); }
    }
    sleep(1);  /* 给线程时间退出 */
    for (int i = g_node_count - 1; i >= 0; i--) {
        if (g_nodes[i].plugin) {
            g_nodes[i].plugin->cleanup();
            LOG_INFO("launcher", "  stopped %s", g_nodes[i].name);
        }
        /* NOTE: dlclose 延迟到 message_bus_destroy 之后执行。
         * MessageBus 的 dispatch 线程在 bus 销毁前仍在运行，可能调用
         * 节点注册的订阅回调；若提前 dlclose 卸载了 .so 代码段，
         * dispatch 线程就会跳转到已解除映射的内存 → SIGSEGV。 */
    }
    return run_rc;
}

/* ── fork+exec 多进程模式 ─────────────────────────────────── */

static pid_t launch_node_process(const NodeDesc* nd, const char* self_exe,
                                 const char* config_path, int duration) {
#if defined(_WIN32)
    (void)nd; (void)self_exe; (void)config_path; (void)duration;
    LOG_WARN("launcher", "--multi is not supported on native Windows; use single-process mode");
    return -1;
#else
    pid_t pid = fork();
    if (pid < 0) { LOG_WARN("launcher", "fork %s: %s", nd->name, strerror(errno)); return -1; }
    if (pid == 0) {
        /* 独立进程组：关停时整组信号，节点派生的孙进程不留孤儿
         * 继续持有 SHM/端口。 */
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
    return pid;
#endif
}

#if !defined(_WIN32)
/**
 * 关停全部存活子进程：SIGTERM → 限时等待 → SIGKILL 升级。
 * 超时被强杀的节点记入 ledger（必需节点强杀使 launcher 非零退出）。
 * 只对未回收的 pid 发信号，杜绝 pid 复用误杀。
 * @return 被 SIGKILL 强杀的节点数
 */
/* 整组发信号（孙进程一并关停）；组不存在时退回单 pid。 */
static void kill_node_group(pid_t pid, int sig) {
    if (kill(-pid, sig) != 0 && errno == ESRCH) kill(pid, sig);
}

static int shutdown_children(StartLedger* led) {
    int alive = 0;
    for (int i = 0; i < g_node_count; i++) {
        NodeDesc* nd = &g_nodes[i];
        if (nd->pid > 0 && !nd->reaped) {
            kill_node_group(nd->pid, SIGTERM);
            alive++;
        }
    }
    if (alive == 0) return 0;

    int timeout_sec = 5;
    const char* env = getenv("FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC");
    if (env && env[0]) {
        int v = atoi(env);
        if (v > 0) timeout_sec = v;
    }
    uint64_t deadline = clock_now_monotonic_wall_us() +
                        (uint64_t)timeout_sec * 1000000ULL;
    /* 逐 pid 回收：waitpid(-1) 会偷走非节点子进程的 status。 */
    while (alive > 0 && clock_now_monotonic_wall_us() < deadline) {
        bool progressed = false;
        for (int i = 0; i < g_node_count; i++) {
            NodeDesc* nd = &g_nodes[i];
            if (nd->pid <= 0 || nd->reaped) continue;
            int status;
            pid_t done = waitpid(nd->pid, &status, WNOHANG);
            if (done == nd->pid || (done < 0 && errno == ECHILD)) {
                nd->reaped = true;
                alive--;
                progressed = true;
            }
        }
        if (!progressed) usleep(50000);
    }

    int killed = 0;
    for (int i = 0; i < g_node_count; i++) {
        NodeDesc* nd = &g_nodes[i];
        if (nd->pid > 0 && !nd->reaped) {
            char why[160];
            snprintf(why, sizeof(why),
                     "ignored SIGTERM for %ds during shutdown — SIGKILL",
                     timeout_sec);
            nd->failed = true;
            ledger_fail(led, nd, why);
            kill_node_group(nd->pid, SIGKILL);
            killed++;
        }
    }
    /* SIGKILL 后限时回收：D 状态（不可中断睡眠）子进程仍可永久挂，
     * 不许阻塞 waitpid 把 launcher 一起拖死；超时点名放弃回收。 */
    uint64_t kill_deadline = clock_now_monotonic_wall_us() + 5000000ULL;
    for (int i = 0; i < g_node_count; i++) {
        NodeDesc* nd = &g_nodes[i];
        if (nd->pid <= 0 || nd->reaped) continue;
        for (;;) {
            int status;
            pid_t done = waitpid(nd->pid, &status, WNOHANG);
            if (done == nd->pid || (done < 0 && errno == ECHILD)) {
                nd->reaped = true;
                break;
            }
            if (clock_now_monotonic_wall_us() >= kill_deadline) {
                LOG_ERROR("launcher",
                          "node '%s' (pid=%d) not reaped within 5s after "
                          "SIGKILL (uninterruptible sleep?) — abandoning reap",
                          nd->name, (int)nd->pid);
                break;
            }
            usleep(50000);
        }
    }
    return killed;
}
#endif

#if !defined(_WIN32)
/**
 * 非阻塞回收已退出子进程并按契约记账。
 * 异常退出 = 非零码 / 信号 / 提前退出（duration 未到或无限运行中退出）。
 * 可选节点死亡若有必需节点依赖它，级联记必需失败。
 * @return 本轮回收数；*required_died 置 true 表示有必需节点异常退出
 *         （或级联），调用方应关停 pipeline。
 */
static int reap_exited_children(StartLedger* led, uint64_t start_us,
                                int duration, bool* required_died) {
    int reaped = 0;
    for (int idx = 0; idx < g_node_count; idx++) {
        NodeDesc* nd = &g_nodes[idx];
        if (nd->pid <= 0 || nd->reaped) continue;
        int status;
        pid_t done = waitpid(nd->pid, &status, WNOHANG);
        if (done != nd->pid) continue;
        nd->reaped = true;
        reaped++;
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
        if (!nd->optional) {
            *required_died = true;
            continue;
        }
        /* depends 级联：必需节点依赖的可选节点死了，运行前提不成立 */
        for (int i = 0; i < g_node_count; i++) {
            NodeDesc* dep = &g_nodes[i];
            if (dep->optional || dep->failed || !dep->auto_start ||
                dep->replay_disabled)
                continue;
            for (int d = 0; d < dep->depends_count; d++) {
                if (strcmp(dep->depends[d], nd->name) == 0) {
                    char cwhy[192];
                    snprintf(cwhy, sizeof(cwhy),
                             "dependency '%s' died", nd->name);
                    dep->failed = true;
                    ledger_fail(led, dep, cwhy);
                    *required_died = true;
                    break;
                }
            }
        }
    }
    return reaped;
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
            LOG_INFO("launcher", "[%d/%d] skipped %-16s  (replay-supplied source)",
                     i + 1, g_node_count, nd->name);
            continue;
        }
        if (!nd->auto_start) {
            LOG_INFO("launcher", "[%d/%d] skipped %-16s  (auto_start=false)",
                     i + 1, g_node_count, nd->name);
            continue;
        }
        if (nd->failed) continue;  /* 已被级联记账，不再拉起 */
        /* spawn 前回收已死依赖并复查级联：可选依赖 fork/init/start
         * 失败时必需依赖者不许照常拉起（⑥ R2）。 */
        bool dep_died = false;
        reap_exited_children(&led, start_us, duration, &dep_died);
        if (dep_died) break;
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
            started++;
            LOG_INFO("launcher", "[%d/%d] started %-16s  pid=%d", i+1, g_node_count, nd->name, (int)nd->pid);
        } else {
            nd->failed = true;
            ledger_fail(&led, nd, "fork/exec of flow_node_host failed");
        }
        usleep((unsigned)stagger_ms * 1000);
    }

    /* 摘要前先扫一遍已死子进程：init 失败的 host 在 stagger 期间就
     * 退出了，不许先打 all nodes started 再发现。 */
    bool required_died = false;
    reap_exited_children(&led, start_us, duration, &required_died);
    if (interrupted && attempted_spawn < eligible) {
        LOG_ERROR("launcher", "interrupted during startup (%d/%d node(s) "
                  "attempted) — not reporting a partial pipeline as started",
                  attempted_spawn, eligible);
        shutdown_children(&led);
        return ERR_INTERNAL;
    }
    if (led.required_failed > 0) {
        LOG_ERROR("launcher",
                  "startup contract violated: %d required node(s) failed "
                  "to launch [%s] — shutting down the rest",
                  led.required_failed, led.required_names);
        shutdown_children(&led);
        return ERR_INTERNAL;
    }
    /* 摘要计数与真实存活对账：started 含已死的可选子进程，此前
     * 全部可选子进程 init 即死也报 running 退 0。 */
    int alive_now = 0;
    for (int i = 0; i < g_node_count; i++)
        if (g_nodes[i].pid > 0 && !g_nodes[i].reaped) alive_now++;
    if (alive_now == 0 && !(replay && replay->enabled)) {
        LOG_ERROR("launcher",
                  "0 node process(es) running (%d configured, %d started, "
                  "%d optional failed [%s]) — refusing to idle as if running",
                  g_node_count, started, led.optional_failed,
                  led.optional_names);
        return ERR_NOT_FOUND;
    }
    if (led.optional_failed > 0)
        LOG_WARN("launcher", "DEGRADED: %d optional node(s) failed [%s]; "
                 "%d node process(es) running (%ds)",
                 led.optional_failed, led.optional_names, alive_now, duration);
    else
        LOG_INFO("launcher", "all nodes started (%d node process(es), %ds) — dashboard: http://localhost:8800", alive_now, duration);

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
        int grace_sec = 5;
        const char* genv = getenv("FLOW_LAUNCHER_DURATION_GRACE_SEC");
        if (genv && genv[0]) {
            int v = atoi(genv);
            if (v >= 0) grace_sec = v;
        }
        /* host 的 duration 从各自 fork 后起算，最后一个节点晚
         * stagger*eligible 才退出，截止必须把这段算进去，否则健康
         * pipeline 也会被误报 forcing shutdown。 */
        deadline_us = start_us +
                      (uint64_t)(duration + grace_sec) * 1000000ULL +
                      (uint64_t)stagger_ms * (uint64_t)eligible * 1000ULL;
    }
    while (g_running) {
        int alive = 0;
        for (int i = 0; i < g_node_count; i++)
            if (g_nodes[i].pid > 0 && !g_nodes[i].reaped) alive++;
        if (alive == 0) break;
        if (deadline_us && clock_now_monotonic_wall_us() >= deadline_us) {
            LOG_WARN("launcher",
                     "duration %ds + grace expired with %d node process(es) "
                     "still alive — forcing shutdown (wedged stop/init?)",
                     duration, alive);
            break;
        }

        bool died = false;
        int n = reap_exited_children(&led, start_us, duration, &died);
        if (died) {
            LOG_ERROR("launcher",
                      "required node died [%s] — shutting down pipeline",
                      led.required_names);
            run_rc = ERR_INTERNAL;
            break;
        }
        if (n == 0) usleep(100000);
    }

    int killed = shutdown_children(&led);
    if (killed > 0 && led.required_failed > 0 && run_rc == 0)
        run_rc = ERR_TIMEOUT;
    if (led.required_failed > 0 && run_rc == 0)
        run_rc = ERR_INTERNAL;
    if (led.optional_failed > 0 && run_rc == 0)
        LOG_WARN("launcher", "DEGRADED shutdown: optional node(s) failed [%s]",
                 led.optional_names);
    return run_rc;
#endif
}

/* ── main ────────────────────────────────────────────────── */

int main(int argc, char** argv) {
    fp_env_init();  /* FTZ/DAZ：防 denormal 进 JSON 触发 glibc strtod 断言 */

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
        else if (strcmp(argv[i], "--multi") == 0) multi_mode = 1;
        else if (argv[i][0] != '-') config_path = argv[i];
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
            log_shutdown();
            return 1;
        }
        LOG_INFO("launcher", "replay prepared: %d bag topic(s) selected", replay.selected_topic_count);
    }

    signal(SIGINT, sig_handler); signal(SIGTERM, sig_handler);

    if (clock_mode != CLOCK_MODE_SOFT_RT || sim_seed != 0ULL) {
        char shm_name[64];
        snprintf(shm_name, sizeof(shm_name), "/flowengine_clock_%d", (int)getpid());
        if (clock_attach_shm(shm_name, true) == 0) {
#if !defined(_WIN32)
            setenv("FLOW_CLOCK_SHM", shm_name, 1);
#endif
        }
        clock_set_step_us(step_us);
        clock_set_seed(sim_seed);
        clock_set_sim_time(0);
        clock_set_mode(clock_mode);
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
                log_shutdown();
                return 1;
            }
            BagReader* replay_reader = bag_reader_open(replay.bag_path);
            if (!replay_reader ||
                advertise_replay_topics(replay_transport, replay_reader,
                                        replay.selected_topics,
                                        replay.selected_topic_count) != ERR_OK) {
                LOG_WARN("launcher", "failed to pre-advertise replay IPC topics");
                if (replay_reader) bag_reader_close(replay_reader);
                transport_stop(replay_transport);
                transport_destroy(replay_transport);
                message_bus_destroy(replay_bus);
                log_shutdown();
                return 1;
            }
            bag_reader_close(replay_reader);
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
            (void)flow_registry_register_task(nd->name, nd->name, nd->library,
                                        ni > 0 ? inputs : NULL,
                                        no > 0 ? outputs : NULL,
                                        NULL);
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

        if (bag_writer) {
            bag_writer_close(bag_writer);
            LOG_INFO("launcher", "bag saved: %s", bag_path);
        }

        LOG_INFO("launcher", "stopping scheduler...");
        scheduler_stop(scheduler);  scheduler_destroy(scheduler);
        LOG_INFO("launcher", "stopping transport...");
        transport_stop(transport);  transport_destroy(transport);
        LOG_INFO("launcher", "stopping discovery...");
        discovery_stop(discovery);  discovery_destroy(discovery);
        LOG_INFO("launcher", "destroying message bus...");
        message_bus_destroy(bus);
        LOG_INFO("launcher", "message bus destroyed");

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
            if (g_nodes[i].lib_handle) { dlclose(g_nodes[i].lib_handle); g_nodes[i].lib_handle = NULL; }
        }
#endif
        LOG_INFO("launcher", "shutdown complete");
    }

    clock_detach_shm();
    log_shutdown();
    return nodes_rc == 0 ? 0 : 1;
}
