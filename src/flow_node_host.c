/**
 * flow_node_host.c — 单节点插件宿主进程
 *
 * 设计意图: 让「多进程模式」与「单进程 dlopen 模式」复用同一份 NodePlugin .so。
 *
 * 背景:
 *   flow_launcher 有两种启动模式:
 *     - 单进程 (dlopen): 所有 .so 加载进同一进程, 共享 MessageBus, 进程内零拷贝
 *     - 多进程 (fork+exec): 每个节点一个独立进程, 通过 discovery + IPC 桥接通信
 *
 *   历史上多进程模式 exec 的是 `flow_e2e --role <name>` 单体 demo (已移除),
 *   导致节点逻辑在 e2e_demo.c 和 modules/adas_nodes 下的 .c 文件里各存一份 (copy-paste 债)。
 *
 *   flow_node_host 是「进程模式」的正确载体: 它只做一件事 —— 在自己的进程里
 *   dlopen 一个 NodePlugin .so, 自建 IPC 桥接基础设施, 跑该节点的生命周期。
 *   这样同一份 .so 既能被 launcher 拉进共享进程当线程, 也能被 host 起成独立进程。
 *
 * 用法:
 *   flow_node_host <config_path> <node_name> [duration_sec]
 *
 *   config_path  — pipeline.json (与 flow_launcher 相同)
 *   node_name    — 要在本进程中启动的节点名 (config 里的 processes[].name)
 *   duration_sec — 运行秒数 (<=0 表示持续运行直到 SIGINT/SIGTERM)
 *
 * 与 flow_launcher run_dlopen_mode 的一致性:
 *   本宿主对 params 来源、QoS 应用逻辑与单进程模式保持完全一致,
 *   区别仅在于 transport 使用 TRANSPORT_IPC (跨进程) 而非 TRANSPORT_LOCAL。
 */

#include "fp_env.h"
#include "fault_inject.h"   /* L3-P2: env 驱动的故障注入（--multi 模式） */
#include "clock_service.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <dlfcn.h>

#include "logger.h"
#include "node_plugin.h"
#include "message_bus.h"
#include "transport.h"
#include "discovery.h"
#include "scheduler.h"
#include "config_manager.h"
#include "adas_msgs_gen.h"
#include "stats_bridge.h"
#include "ipc_channel.h"
#include "hook_watchdog.h"

static volatile int g_running = 1;

/* 单节点生命周期 progression（⑥ R6，与 launcher 状态机同口径）：
 * CONFIGURED → LOADED → INITED → STARTED → STOPPED → CLEANED。
 * init 失败不调 cleanup（cleanup 契约要求 init 成功）；start 失败
 * 调 stop+cleanup（可能已部分启动线程）。钩子调用前校验状态，
 * 非法顺序显式报错非零退出，不靠 goto 路径自觉数次数。 */
typedef enum {
    HOST_CONFIGURED = 0, HOST_LOADED, HOST_INITED,
    HOST_STARTED, HOST_STOPPED, HOST_CLEANED
} HostLifecycle;
/* 钩子 wrapper（⑥ R7 架构席 G4）：此前 lifecycle 只是变量赋值+
 * stop 前一处检查（检查后照样调 stop），不是守卫。现在与
 * launcher 同口径：前置状态不对拒绝执行钩子并记 violation，
 * 钩子全程看门狗计时（楔死有界非零退出）。 */
static const char* g_host_node_name = "?";
static bool g_host_violation = false;
static int host_call_init(HostLifecycle* lc, NodePlugin* plugin,
                          MessageBus* bus, Transport* transport,
                          DiscoveryManager* discovery,
                          Scheduler* scheduler, const char* params) {
    if (*lc != HOST_LOADED) {
        LOG_ERROR("node_host", "node '%s' init() refused in "
                  "lifecycle %d", g_host_node_name, (int)*lc);
        g_host_violation = true;
        return -1;
    }
    HookWatchdog wd;
    hook_watchdog_arm(&wd, g_host_node_name, "init()");
    int rc = plugin->init(bus, transport, discovery, scheduler, params);
    hook_watchdog_disarm(&wd);
    if (rc == 0) *lc = HOST_INITED;
    return rc;
}
static int host_call_start(HostLifecycle* lc, NodePlugin* plugin) {
    if (*lc != HOST_INITED) {
        LOG_ERROR("node_host", "node '%s' start() refused in "
                  "lifecycle %d", g_host_node_name, (int)*lc);
        g_host_violation = true;
        return -1;
    }
    HookWatchdog wd;
    hook_watchdog_arm(&wd, g_host_node_name, "start()");
    int rc = plugin->start();
    hook_watchdog_disarm(&wd);
    if (rc == 0) *lc = HOST_STARTED;
    return rc;
}
static void host_call_stop(HostLifecycle* lc, NodePlugin* plugin) {
    /* STARTED 正常 stop；INITED 是 start 失败后的 stop。 */
    if (*lc != HOST_STARTED && *lc != HOST_INITED) {
        LOG_ERROR("node_host", "node '%s' stop() refused in "
                  "lifecycle %d", g_host_node_name, (int)*lc);
        g_host_violation = true;
        return;
    }
    HookWatchdog wd;
    hook_watchdog_arm(&wd, g_host_node_name, "stop()");
    plugin->stop();
    hook_watchdog_disarm(&wd);
    *lc = HOST_STOPPED;
}
static void host_call_cleanup(HostLifecycle* lc, NodePlugin* plugin) {
    if (*lc != HOST_STOPPED && *lc != HOST_INITED) {
        LOG_ERROR("node_host", "node '%s' cleanup() refused in "
                  "lifecycle %d", g_host_node_name, (int)*lc);
        g_host_violation = true;
        return;
    }
    HookWatchdog wd;
    /* 托管任务先收口（join+注销），再让插件 cleanup free 上下文；
     * 顺序反了调度器 entry 悬垂（见 node_stop_managed）。 */
    node_stop_managed(plugin);
    hook_watchdog_arm(&wd, g_host_node_name, "cleanup()");
    plugin->cleanup();
    hook_watchdog_disarm(&wd);
    *lc = HOST_CLEANED;
}
/* dlclose 生命周期守卫（⑥ R8 架构席 G5）：正常/start 失败路径
 * cleanup 被 wrapper 拒绝时 violation 已记，但此前 dlclose 照常
 * 执行——与 launcher 同口径，lifecycle 非 HOST_CLEANED 拒绝
 * 卸载点名（进程退出回收）。init/校验失败路径不走此守卫：
 * cleanup 契约要求 init 成功，那两处 dlclose 是定案路径，
 * 但同样经看门狗 helper（析构楔死有界，R8 H1）。 */
static void host_dlclose_checked(HostLifecycle lc, void* lib) {
    if (lc != HOST_CLEANED) {
        LOG_ERROR("node_host", "node '%s' dlclose refused in "
                  "lifecycle %d — leaving library mapped, exit "
                  "will be nonzero", g_host_node_name, (int)lc);
        g_host_violation = true;
        return;
    }
    if (hook_watchdog_dlclose(g_host_node_name, lib) != 0) {
        /* dlclose rc 进账（⑥ R9 架构席 G2）：helper 已点名，
         * 收尾失败记 violation 进退出码。 */
        LOG_ERROR("node_host", "node '%s' dlclose failed — exit "
                  "will be nonzero", g_host_node_name);
        g_host_violation = true;
    }
}
static void sig_handler(int sig) { (void)sig; g_running = 0; }

/* 在 config 中按名字查找节点。返回索引, 未找到返回 -1。 */
static int find_node(const LauncherConfig* cfg, const char* name) {
    for (int i = 0; i < cfg->process_count; i++) {
        if (strcmp(cfg->processes[i].name, name) == 0) return i;
    }
    return -1;
}

/* 为该节点的所有 publish topic 应用 QoS (逻辑与 flow_launcher 一致)。 */
static void apply_qos(MessageBus* bus, const ProcessConfig* pc) {
    for (int k = 0; k < pc->publish_count; k++) {
        const TopicDecl* td = &pc->publish[k];
        if (td->qos_depth > 0 || td->qos_policy[0]) {
            TopicQos tq = {0};
            tq.depth       = (uint32_t)(td->qos_depth > 0 ? td->qos_depth : 8);
            tq.policy      = strcmp(td->qos_policy, "block") == 0 ? QOS_BLOCK :
                             strcmp(td->qos_policy, "drop_latest") == 0 ? QOS_DROP_LATEST :
                             QOS_DROP_OLDEST;
            tq.reliability = strcmp(td->qos_reliability, "reliable") == 0 ? QOS_RELIABLE
                                                                          : QOS_BEST_EFFORT;
            tq.deadline_ms = (uint32_t)(td->qos_deadline_ms > 0 ? td->qos_deadline_ms : 0);
            tq.lifespan_ms = (uint32_t)(td->qos_lifespan_ms > 0 ? td->qos_lifespan_ms : 0);
            message_bus_set_topic_qos(bus, td->topic, &tq);
        }
    }
}

/* 加载节点 .so, 支持绝对/相对路径与 build/lib/<name> 回退。
 * 回退命中必须明示实际路径，禁止静默换库（与 launcher 同口径）。 */
static void* load_plugin_lib(const char* library, const char* node_name) {
    /* 与 flow_launcher run_dlopen_mode 保持一致的 dlopen flags */
    int dlflags = RTLD_LAZY | RTLD_GLOBAL;
    HookWatchdog wd;
    hook_watchdog_arm(&wd, node_name, "dlopen");
    void* h = dlopen(library, dlflags);
    const char* strict_lib = getenv("FLOW_LAUNCHER_STRICT_LIBRARY");
    if (!h && !(strict_lib && strcmp(strict_lib, "1") == 0)) {
        char alt[512];
        const char* base = strrchr(library, '/');
        base = base ? base + 1 : library;
        snprintf(alt, sizeof(alt), "build/lib/%s", base);
        h = dlopen(alt, dlflags);
        if (h)
            LOG_WARN("node_host",
                     "node '%s': configured library '%s' failed to load; "
                     "loaded FALLBACK '%s' instead — verify this is the "
                     "intended build", node_name, library, alt);
    }
    hook_watchdog_disarm(&wd);
    return h;
}

int main(int argc, char** argv) {
    fp_env_init();  /* FTZ/DAZ：防 denormal 进 JSON 触发 glibc strtod 断言 */
    if (getenv("FLOW_CLOCK_SHM") && getenv("FLOW_CLOCK_SHM")[0] &&
        clock_attach_env_shm() != 0) {
        /* Fail-closed：launcher 声明了共享时钟却挂不上（owner 死/
         * 权限/版本不符），不许无同步照跑 lock-step。 */
        fprintf(stderr,
                "[node_host] clock SHM %s attach failed — explicit exit\n",
                getenv("FLOW_CLOCK_SHM"));
        return 1;
    }

    /* ── L3-P2 故障注入（env 驱动，默认关闭）────────────────────────
     * 多进程模式（flow_launcher --multi fork+exec 本 host）下每个节点是独立
     * 进程，各自继承 FLOW_FAULT_INJECT，故必须**在 host 侧也初始化**——
     * 只在 launcher 初始化会让 --multi 模式静默无注入。
     * 时间基用各自进程的 clock_now_us()：多进程下各进程起点略有差异，但注入
     * 规则按"起始后 N 毫秒"表达，量级（秒）远大于进程启动抖动，不影响判定。 */
    fault_inject_init(getenv("FLOW_FAULT_INJECT"), clock_now_us());

    if (argc < 3) {
        fprintf(stderr,
                "usage: %s <config_path> <node_name> [duration_sec]\n", argv[0]);
        return 2;
    }
    const char* config_path = argv[1];
    const char* node_name   = argv[2];
    g_host_node_name = node_name;
    int duration            = argc > 3 ? atoi(argv[3]) : 0;

    /* 按模块名写独立日志文件：/tmp/flow_logs/{node_name}.log
     * 环境变量 FLOW_LOG_DIR 可覆盖日志目录。未设置模块名时用 PID 兜底。 */
    const char* log_dir = getenv("FLOW_LOG_DIR");
    if (!log_dir || !log_dir[0]) log_dir = "/tmp/flow_logs";
    mkdir(log_dir, 0755);
    char log_path[320];
    const char* log_name = (node_name && node_name[0]) ? node_name : NULL;
    if (log_name) {
        snprintf(log_path, sizeof(log_path), "%s/%s.log", log_dir, log_name);
    } else {
        snprintf(log_path, sizeof(log_path), "%s/pid_%d.log", log_dir, (int)getpid());
    }
    log_init(LOG_INFO, log_path);
    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    adas_msgs_register_all();

    LauncherConfig* cfg = config_load(config_path);
    if (!cfg) {
        LOG_WARN("node_host", "failed to load config: %s", config_path);
        log_shutdown();
        return 1;
    }
    int idx = find_node(cfg, node_name);
    if (idx < 0) {
        LOG_WARN("node_host", "node '%s' not found in %s", node_name, config_path);
        config_free(cfg);
        log_shutdown();
        return 1;
    }
    ProcessConfig* pc = &cfg->processes[idx];

    if (pc->parse_error[0]) {
        LOG_ERROR("node_host", "node '%s': config %s — refusing to start",
                  node_name, pc->parse_error);
        config_free(cfg);
        log_shutdown();
        return 1;
    }
    if (!pc->library_path[0]) {
        LOG_ERROR("node_host", "node '%s' has no library_path", node_name);
        config_free(cfg);
        log_shutdown();
        return 1;
    }
    if (pc->has_scheduling || pc->has_resources || pc->has_priority) {
        LOG_ERROR("node_host",
                  "node '%s' declares %s%s%s but the host does not "
                  "implement it — refusing to start instead of silently "
                  "ignoring it", node_name,
                  pc->has_scheduling ? "scheduling " : "",
                  pc->has_resources ? "resources " : "",
                  pc->has_priority ? "priority" : "");
        config_free(cfg);
        log_shutdown();
        return 1;
    }
    if (!pc->auto_start)
        LOG_WARN("node_host",
                 "node '%s' has auto_start=false but was launched "
                 "explicitly — running anyway", node_name);

    LOG_INFO("node_host", "starting node '%s' (%s) as standalone process pid=%d",
             node_name, pc->library_path, (int)getpid());

    /* ── 基础设施 (跨进程: IPC 桥接) ─────────────────────────── */
    MessageBus* bus = message_bus_create(node_name);
    apply_qos(bus, pc);

    DiscoveryManager* discovery =
        discovery_create(node_name, CAP_PUBLISHER | CAP_SUBSCRIBER | CAP_FUSION);
    if (!discovery) {
        /* create 失败贯穿（R14）：FLOW_NET_AUTH_PSK 非法等
         * fail-closed 拒绝必须让本节点进程非零退出，不得
         * 带 NULL 继续跑成无发现的孤岛节点。 */
        LOG_ERROR("node_host",
                  "discovery_create failed for node '%s'; refusing to start",
                  node_name);
        message_bus_destroy(bus);
        config_free(cfg);
        clock_detach_shm();
        log_shutdown();
        return 1;
    }
    discovery_start(discovery);

    /* TRANSPORT_IPC: 跨进程节点通过共享内存 + discovery 桥接 topic */
    Transport* transport = transport_create(bus, discovery, TRANSPORT_IPC);
    transport_start(transport);

    SchedulerConfig scfg = SCHEDULER_CONFIG_DEFAULT;
    scfg.mode = (SchedulerMode)cfg->scheduler.mode;  /* 读配置，不再写死 0=classic 1=choreo */
    LOG_INFO("node_host", "scheduler mode: %s",
             scfg.mode == SCHEDULER_MODE_CHOREO ? "choreo" : "classic");
    Scheduler* scheduler = scheduler_create(&scfg);
    scheduler_set_choreo_bus(scheduler, bus);
    scheduler_start(scheduler);

    /* ── 加载并启动节点插件 ────────────────────────────────────
     * 启动成败契约（⑥ 第一刀）：dlopen/符号/校验/init/start 任一失败，
     * 本进程非零退出。此前 goto teardown 后 return 0，子进程失败在
     * 退出码上完全不可见，父进程想判也判不了。 */
    int exit_code = 0;
    void* lib = load_plugin_lib(pc->library_path, node_name);
    if (!lib) {
        const char* dlerr = dlerror();  /* dlerror() 调用即清除，只能取一次 */
        LOG_ERROR("node_host", "node '%s': dlopen %s failed: %s",
                  node_name, pc->library_path,
                  dlerr ? dlerr : "(unknown)");
        exit_code = 1;
        goto teardown;
    }

    NodeGetPluginFn get_fn = (NodeGetPluginFn)dlsym(lib, NODE_PLUGIN_SYMBOL);
    if (!get_fn) {
        LOG_ERROR("node_host", "node '%s': %s: symbol '%s' not found",
                  node_name, pc->library_path, NODE_PLUGIN_SYMBOL);
        if (hook_watchdog_dlclose(node_name, lib) != 0)
            g_host_violation = true;  /* R10 G1 口径对齐：rc 进账 */
        exit_code = 1;
        goto teardown;
    }

    HookWatchdog get_wd;
    hook_watchdog_arm(&get_wd, node_name, "node_get_plugin()");
    NodePlugin* plugin = get_fn();
    hook_watchdog_disarm(&get_wd);
    /* ABI + 生命周期钩子校验与 launcher dlopen 模式共用一份口径
     * （此前本模式不查 api_version、两边都不查函数指针）。 */
    char verr[256];
    int vrc = node_plugin_validate(plugin, verr, sizeof(verr));
    if (vrc < 0) {
        LOG_ERROR("node_host", "node '%s': %s: %s",
                  node_name, pc->library_path, verr);
        if (hook_watchdog_dlclose(node_name, lib) != 0)
            g_host_violation = true;  /* R10 G1 口径对齐：rc 进账 */
        exit_code = 1;
        goto teardown;
    }
    if (vrc == 1)
        LOG_WARN("node_host",
                 "%s: plugin declares no ABI version (expected %u) — "
                 "loading as legacy, behavior may be undefined",
                 pc->library_path, NODE_PLUGIN_API_VERSION);

    if (plugin->name && strcmp(plugin->name, node_name) != 0)
        LOG_WARN("node_host",
                 "node '%s': plugin reports name '%s' (%s) — possible "
                 "wrong/stale library loaded for this node",
                 node_name, plugin->name, pc->library_path);
    HostLifecycle lifecycle = HOST_LOADED;  /* dlopen+校验已通过 */
    int init_rc = host_call_init(&lifecycle, plugin, bus, transport,
                                 discovery, scheduler,
                                 pc->params[0] ? pc->params : NULL);
    if (init_rc != 0) {
        LOG_ERROR("node_host", "node '%s' init() returned %d",
                  node_name, init_rc);
        /* init 未成功不调 cleanup：插件资源状态未知，cleanup
         * 契约要求 init 成功后才可调用（node_plugin.h）。 */
        if (hook_watchdog_dlclose(node_name, lib) != 0)
            g_host_violation = true;  /* R10 G1 口径对齐：rc 进账 */
        exit_code = 1;
        goto teardown;
    }

    int start_rc = host_call_start(&lifecycle, plugin);
    if (start_rc != 0) {
        LOG_ERROR("node_host", "node '%s' start() returned %d",
                  node_name, start_rc);
        /* start 失败仍 stop+cleanup：插件可能已部分启动线程。 */
        host_call_stop(&lifecycle, plugin);
        host_call_cleanup(&lifecycle, plugin);
        host_dlclose_checked(lifecycle, lib);
        exit_code = 1;
        goto teardown;
    }
    /* readiness 回执：launcher --multi 靠它做依赖 settle 与摘要
     * settle（init+start 成功才算 started，pid 存活不算证据）。
     * 直跑 host 无此 env 时无操作。写后立即关，插件派生的
     * 孙进程不长期持有写端。 */
    {
        const char* ready_fd_env = getenv("FLOW_NODE_HOST_READY_FD");
        if (ready_fd_env && ready_fd_env[0]) {
            int ready_fd = atoi(ready_fd_env);
            if (ready_fd >= 0) {
                ssize_t w = write(ready_fd, "R", 1);
                (void)w;
                close(ready_fd);
            }
            unsetenv("FLOW_NODE_HOST_READY_FD");
        }
    }
    LOG_INFO("node_host", "node '%s' running (%s) — v%s: %s",
             node_name, duration > 0 ? "timed" : "until-signal",
             plugin->version ? plugin->version : "?",
             plugin->description ? plugin->description : "");

    /* ── stats bridge publisher: 定期上报本进程 bus stats ──────────
     * 多进程模式下每个节点进程有独立 MessageBus，monitor_node 无法直接
     * 读取。必须经 stats bridge IPC 上报，monitor_node 订阅聚合后写入
     * dashboard JSON，否则 charts 恒为 0。source_name 用节点名区分。
     * publisher 先 open（创建共享内存），monitor 的 subscriber 后连接。 */
    IpcChannel* stats_ch = stats_bridge_publisher_open();
    if (stats_ch) {
        LOG_INFO("node_host", "stats bridge publisher opened (source=%s)", node_name);
    } else {
        LOG_WARN("node_host", "stats bridge publisher open failed (flowmond not running yet)");
    }

    /* 主循环：每秒唤醒一次，每 5 秒上报一次 stats */
    if (duration > 0) {
        for (int t = 0; t < duration && g_running; t++) {
            sleep(1);
            if (stats_ch && (t % 5) == 0) {
                stats_bridge_publish(stats_ch, bus, node_name);
            }
        }
    } else {
        int t = 0;
        while (g_running) {
            sleep(1);
            if (stats_ch && (t++ % 5) == 0) {
                stats_bridge_publish(stats_ch, bus, node_name);
            }
        }
    }

    /* 优雅停止 */
    if (stats_ch) { ipc_channel_close(stats_ch); stats_ch = NULL; }
    host_call_stop(&lifecycle, plugin);
    sleep(1);
    host_call_cleanup(&lifecycle, plugin);
    host_dlclose_checked(lifecycle, lib);
    LOG_INFO("node_host", "node '%s' stopped", node_name);

teardown:
    /* violation/arm 失败统一在此进退出码（⑥ R9 可靠性席 G2）：
     * 此前只在正常收尾查，goto teardown 的失败路径靠 exit_code
     * 本就为 1 兜底——将来新增「失败后降级退 0」路径会静默漏。
     * 一处收口，所有路径同口径。 */
    if ((g_host_violation || hook_watchdog_arm_failed()) &&
        exit_code == 0)
        exit_code = 1;
    /* 先停调度线程，再拆 transport/discovery/bus（dispatch 线程
     * 停净、choreo 回调不再进入），最后 scheduler_destroy 释放
     * choreo ctx：顺序反了 dispatch 在途回调读已释放 ctx
     * （2026-12-19 合并波 ASAN --multi 实测 UAF）。 */
    scheduler_stop(scheduler);
    transport_stop(transport);  transport_destroy(transport);
    discovery_stop(discovery);  discovery_destroy(discovery);
    message_bus_destroy(bus);
    scheduler_destroy(scheduler);
    config_free(cfg);
    clock_detach_shm();
    log_shutdown();
    return exit_code;
}
