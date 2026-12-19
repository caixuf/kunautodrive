/**
 * flowmond.c — FlowEngine 监控守护进程 (独立进程, cyber_monitor 等价物)
 *
 * 用法:
 *   flowmond [--port 8800] [--bind 127.0.0.1] [--config monitor.json] [--html-path PATH]
 *
 *   --bind  监听地址，默认 127.0.0.1（仅本机）。容器/远程访问用 --bind 0.0.0.0，
 *           或设置环境变量 FLOWMOND_BIND_ADDR。
 *
 * 功能:
 *   - UDP 发现所有业务节点
 *   - HTTP Dashboard (:8800) — 实时 topic 监控表（本地 + 远程进程统计）
 *   - JSON API — /api/topology /api/topics /api/stream
 *   - IPC stats bridge — 聚合 flow_launcher 等进程的 bus 统计数据
 *   - 告警规则引擎
 *   - 独立进程，不影响业务节点性能
 *
 * 编译: 由 CMakeLists.txt 自动处理
 */

#include "fp_env.h"
#include "message_bus.h"
#include "discovery.h"
#include "monitor_server.h"
#include "stats_bridge.h"
#include "dashboard_bridge.h"
#include "logger.h"
#include "crash_handler.h"
#include <libgen.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/stat.h>

static volatile bool g_running = true;

static void sig_handler(int sig) {
    (void)sig;
    g_running = false;
}

/* ── IPC stats bridge ────────────────────────────────────── */

/** Called by the IPC background thread when a StatsPacket arrives */
static void on_remote_stats(const Message* msg, void* user_data) {
    if (!msg || msg->data_size < sizeof(StatsPacket)) return;
    MonitorServer* ms = (MonitorServer*)user_data;
    const StatsPacket* pkt = (const StatsPacket*)msg->data;
    monitor_server_inject_remote_stats(ms, pkt);
    /* Stats arrive at ~10Hz — only log count changes to avoid log spam. */
    static uint32_t last_count = 0;
    if (pkt->topic_count != last_count) {
        LOG_INFO("flowmond", "stats bridge: received %u topics from '%s'",
                 pkt->topic_count, pkt->source_name);
        last_count = pkt->topic_count;
    }
}

typedef struct {
    MonitorServer* ms;
} ReconnectArgs;

/* Channel liveness for rejected-content visibility ONLY
 * (07 channel_alive aligned to 01 single authority at merge):
 * publisher sending, segment heartbeat fresh, not degraded =
 * channel healthy, so a growing accepted age means content is
 * being rejected by schema/timestamp gates. This predicate
 * gates the one-time WARN; it must NOT drive close/reopen --
 * death detection + generation reconnect are owned solely by
 * the IPC channel layer (health.degraded). */
static bool channel_alive(IpcChannel* sub) {
    IpcChannelHealth health;
    if (!sub || ipc_channel_get_health(sub, &health) != 0) return false;
    return !health.degraded &&
           health.heartbeat_age_sec <= (double)IPC_RECONNECT_STALE_SEC;
}

/**
 * Background thread: keep trying to connect to the stats IPC channel
 * published by business processes (e.g., flow_launcher).
 *
 * Death detection has ONE authority: the IPC channel layer
 * (owner liveness + heartbeat timeout + generation reconnect,
 * surfaced as ipc_channel_get_health().degraded). flowmond must
 * NOT run a second silence-based judge that closes/reopens the
 * channel (R3 H-d): the old 5s age rule fought the channel's
 * 15s heartbeat contract and churned low-frequency topics
 * through close/open cycles while the publisher was alive.
 * Here we only open when absent and log degraded transitions.
 */
static void* stats_bridge_reconnect_fn(void* arg) {
    ReconnectArgs* ra = (ReconnectArgs*)arg;
    IpcChannel* sub = NULL;
    bool was_degraded = false;
    bool warned_rejected = false;

    while (g_running) {
        if (!sub) {
            sub = stats_bridge_subscriber_open(on_remote_stats, ra->ms);
            if (sub) {
                ipc_channel_start(sub);
                was_degraded = false;
                warned_rejected = false;
                LOG_INFO("flowmond", "stats bridge: connected to IPC channel '%s'",
                         STATS_BRIDGE_CHANNEL);
            } else {
                sleep(2);  /* publisher not up yet, retry */
            }
        } else {
            sleep(1);
            IpcChannelHealth health;
            if (ipc_channel_get_health(sub, &health) == 0 &&
                health.degraded != was_degraded) {
                was_degraded = health.degraded;
                LOG_INFO("flowmond", "stats bridge: IPC %s "
                         "(reconnects=%llu drops=%llu)",
                         health.degraded ? "degraded, channel layer "
                                           "reconnecting"
                                         : "recovered",
                         (unsigned long long)health.reconnect_count,
                         (unsigned long long)health.drop_count);
            }
            /* 07 rejected-content visibility, aligned to 01 single
             * authority: channel_alive only gates the one-time WARN.
             * Age alone never closes/reopens the channel -- death
             * detection and generation reconnect belong to the IPC
             * channel layer (degraded above). */
            double age = monitor_server_stats_age_sec(ra->ms);
            if (age > (double)IPC_RECONNECT_STALE_SEC &&
                channel_alive(sub) && !warned_rejected) {
                warned_rejected = true;
                LOG_WARN("flowmond", "stats bridge: channel alive but "
                         "content rejected (age %.0fs), not tearing "
                         "down subscription, see /api/health counters",
                         age);
            }
            if (age <= (double)IPC_RECONNECT_STALE_SEC)
                warned_rejected = false;
        }
    }

    if (sub) ipc_channel_close(sub);
    free(ra);
    return NULL;
}

/* ── Dashboard JSON bridge ──────────────────────────── */

/** Called when a complete dashboard JSON snapshot arrives from monitor_node */
static void on_dashboard_json(const char* json, size_t len, void* user_data) {
    MonitorServer* ms = (MonitorServer*)user_data;
    monitor_server_inject_dashboard_json(ms, json, len);
}

/**
 * Background thread: keep trying to connect to the dashboard IPC channel
 * published by monitor_node.
 *
 * Same single-authority rule as the stats bridge (R3 H-d): the
 * channel layer detects publisher death/restart and reconnects
 * to the new generation itself; flowmond only reports
 * health.degraded into the monitor envelope. No silence-based
 * close/reopen here — a live but low-frequency publisher must
 * not be churned, and a dead one is already degraded-visible
 * and self-healing inside the channel.
 */
static void* dashboard_bridge_reconnect_fn(void* arg) {
    MonitorServer* ms = (MonitorServer*)arg;
    IpcChannel* sub = NULL;
    bool warned_rejected = false;

    while (g_running) {
        /* Report IPC health to the monitor envelope every pass:
         * drop count / reconnects / degraded are visible in
         * /api/topology, not only in logs (R2 ⑦ visibility). */
        if (sub) {
            IpcChannelHealth health;
            if (ipc_channel_get_health(sub, &health) == 0) {
                monitor_server_set_ipc_health(ms, health.drop_count,
                                              health.reconnect_count,
                                              health.degraded);
            }
        } else {
            monitor_server_set_ipc_health(ms, 0, 0, true);
        }
        if (!sub) {
            sub = dashboard_bridge_subscriber_open(on_dashboard_json, ms);
            if (sub) {
                ipc_channel_start(sub);
                LOG_INFO("flowmond", "dashboard bridge: connected to IPC channel '%s'",
                         DASHBOARD_BRIDGE_CHANNEL);
            } else {
                sleep(2);  /* publisher not up yet, retry */
            }
        } else {
            sleep(1);  /* health reported at loop top; channel
                          layer owns death detection + reconnect */
            /* 07 rejected-content WARN only (see stats bridge):
             * channel_alive gates visibility, never teardown. */
            double age = monitor_server_dashboard_age_sec(ms);
            if (age > (double)IPC_RECONNECT_STALE_SEC &&
                channel_alive(sub) && !warned_rejected) {
                warned_rejected = true;
                LOG_WARN("flowmond", "dashboard bridge: channel alive "
                         "but content rejected (age %.0fs), not "
                         "tearing down subscription, see /api/health "
                         "counters", age);
            }
            if (age <= (double)IPC_RECONNECT_STALE_SEC)
                warned_rejected = false;
        }
    }

    if (sub) ipc_channel_close(sub);
    return NULL;
}

/* ── 文件桥接监控线程 ──────────────────────────────────── */
/* 独立 flowmond 拥有自己的 MessageBus, 看不到 flow_launcher 进程内的
 * bus 数据。当 demo.sh 走文件桥接链路时 (monitor 节点周期性写
 * /tmp/flow_topology.json), 此线程轮询该文件并把内容注入 monitor_server,
 * 使 dashboard 能展示拓扑/场景数据。与上面的 IPC dashboard bridge 互补:
 * IPC 通道提供实时 JSON, 文件桥接作为 standalone 兼容回退。
 *
 * 优化：IPC 正常时（dashboard_age < 2s），文件桥接降为 1Hz 低频巡检，
 * 减少不必要的 stat+fopen+fread 开销。IPC 断开后自动恢复 5Hz 轮询。 */
static void* dashboard_file_watcher_fn(void* arg) {
    MonitorServer* ms = (MonitorServer*)arg;
    const char* path = flowengine_state_file();
    uint64_t last_mtime = 0;
    while (g_running) {
        /* IPC 正常时低频巡检，断开后恢复 5Hz */
        double age = monitor_server_dashboard_age_sec(ms);
        bool ipc_alive = (age >= 0.0 && age < (double)MONITOR_FILE_BRIDGE_IPC_ALIVE_SEC);
        int sleep_us = ipc_alive ? 1000000 : 200000;  /* 1Hz vs 5Hz */

        struct stat st;
        if (stat(path, &st) == 0) {
            uint64_t mtime = (uint64_t)st.st_mtime;
            if (mtime != last_mtime) {
                last_mtime = mtime;
                FILE* fp = fopen(path, "rb");
                if (fp) {
                    fseek(fp, 0, SEEK_END);
                    long len = ftell(fp);
                    fseek(fp, 0, SEEK_SET);
                    if (len > 0) {
                        char* data = (char*)malloc((size_t)len + 1);
                        if (data) {
                            size_t n = fread(data, 1, (size_t)len, fp);
                            data[n] = '\0';
                            /* IPC 正常时跳过文件注入，避免重复推送 */
                            if (!ipc_alive) {
                                monitor_server_inject_dashboard_json(ms, data, n);
                            }
                            free(data);
                        }
                    }
                    fclose(fp);
                }
            }
        }
        usleep((unsigned int)sleep_us);
    }
    return NULL;
}

/* ── 告警检查 ────────────────────────────────────────────── */

typedef struct {
    const char* name;
    int         max_drop_rate;       /**< 告警阈值 (每周期) */
    int         max_latency_us;      /**< 延迟告警阈值 */
    int         max_node_offline_sec; /**< 节点离线告警 */
} AlertRule;

static void check_alerts(MessageBus* bus, const AlertRule* rules, int rule_count) {
    TopicStats tstats[32];
    int nt = message_bus_get_all_topic_stats(bus, tstats, 32);

    for (int r = 0; r < rule_count; r++) {
        const AlertRule* rule = &rules[r];

        for (int i = 0; i < nt; i++) {
            /* Check drop rate */
            if (rule->max_drop_rate > 0 && tstats[i].drop_count > 0) {
                double drop_rate = tstats[i].deliver_count > 0
                    ? (double)tstats[i].drop_count / (double)(tstats[i].publish_count + 1) * 100.0
                    : 0;
                if (drop_rate > (double)rule->max_drop_rate) {
                    LOG_WARN("alert", "[%s] %s: drop rate %.1f%% (threshold %d%%)",
                             rule->name, tstats[i].topic, drop_rate, rule->max_drop_rate);
                }
            }

            /* Check latency */
            if (rule->max_latency_us > 0 && tstats[i].deliver_count > 0) {
                uint64_t avg_lat = tstats[i].total_latency_us / tstats[i].deliver_count;
                if ((int64_t)avg_lat > (int64_t)rule->max_latency_us) {
                    LOG_WARN("alert", "[%s] %s: avg latency %luus (threshold %dus)",
                             rule->name, tstats[i].topic,
                             (unsigned long)avg_lat, rule->max_latency_us);
                }
            }
        }
    }
}

/* ══════════════════════════════════════════════════════════ */
/* Main                                                        */
/* ══════════════════════════════════════════════════════════ */

int main(int argc, char** argv) {
    fp_env_init();  /* FTZ/DAZ：防 denormal 进 JSON 触发 glibc strtod 断言 */
    int port = 8800;
    const char* config_file = NULL;
    char html_path[512] = "";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: flowmond [--port 8800] [--bind 127.0.0.1] "
                   "[--config monitor.json] [--html-path PATH]\n");
            return 0;
        }
        else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc)
            port = atoi(argv[++i]);
        else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc)
            config_file = argv[++i];
        else if (strcmp(argv[i], "--html-path") == 0 && i + 1 < argc) {
            snprintf(html_path, sizeof(html_path), "%s", argv[++i]);
        }
        else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
            /* Consumed by monitor_server via FLOWMOND_BIND_ADDR. */
            setenv("FLOWMOND_BIND_ADDR", argv[++i], 1);
        }
        else {
            /* 未知参数 fail-closed：旧行为静默忽略，--help
             * 会直接拉起守护进程占住 8800（2026-12-19 合并波清出三只
             * 孤儿残留），拼错参数也静默按默认端口跑。 */
            fprintf(stderr, "flowmond: unknown argument: %s\n"
                    "Usage: flowmond [--port 8800] [--bind 127.0.0.1] "
                    "[--config monitor.json] [--html-path PATH]\n", argv[i]);
            return 2;
        }
    }

    /* Auto-detect html_path if not specified: look next to the binary */
    if (!html_path[0]) {
        char self_path[1024];
        ssize_t len = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
        if (len > 0) {
            self_path[len] = '\0';
            /* dirname may modify input, use a copy */
            char dir_buf[1024];
            snprintf(dir_buf, sizeof(dir_buf), "%s", self_path);
            char* dir = dirname(dir_buf);
            /* Use modular frontend (flowboard/index.html). */
            snprintf(html_path, sizeof(html_path),
                     "%s/../../tools/flowboard/index.html", dir);
        }
    }

    log_init(LOG_INFO, NULL);
    crash_handler_install();
    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    printf("╔══════════════════════════════════════════╗\n");
    printf("║  FlowEngine Monitor Daemon (flowmond)     ║\n");
    printf("║  Port: %-5d  Config: %-20s ║\n", port, config_file ? config_file : "(defaults)");
    printf("╚══════════════════════════════════════════╝\n\n");

    /* ── 创建本地总线 (监控专用) ── */
    MessageBus* bus = message_bus_create("flowmond_bus");
    LOG_INFO("flowmond", "message bus created");

    /* ── 启动服务发现 ── */
    DiscoveryManager* dm = discovery_create("flowmond", CAP_SUBSCRIBER);
    if (!dm) {
        /* create 失败贯穿（R14）：FLOW_NET_AUTH_PSK 非法等
         * fail-closed 拒绝不得带 NULL 继续当无发现监控跑，
         * 否则配钥意图下静默看不见任何节点还报健康。 */
        LOG_ERROR("flowmond", "discovery_create failed; refusing to start");
        message_bus_destroy(bus);
        log_shutdown();
        return 1;
    }
    discovery_start(dm);
    LOG_INFO("flowmond", "discovery started — watching for nodes");

    /* ── 启动 HTTP 监控服务器 ── */
    MonitorServer* ms = monitor_server_create(bus, dm, port,
                               html_path[0] ? html_path : NULL);
    monitor_server_start(ms);
    LOG_INFO("flowmond", "dashboard: http://localhost:%d", port);
    printf("  Endpoints:\n");
    printf("    /              Live dashboard\n");
    printf("    /api/topology  Bus + topology JSON\n");
    printf("    /api/topics    Per-topic QoS stats (local + remote)\n");
    printf("    /api/stream    SSE real-time push\n");
    printf("\n");

    /* ── IPC stats bridge: subscribe to stats from other processes ── */
    ReconnectArgs* ra = (ReconnectArgs*)malloc(sizeof(ReconnectArgs));
    ra->ms = ms;
    pthread_t stats_reconnect_thread;
    pthread_create(&stats_reconnect_thread, NULL, stats_bridge_reconnect_fn, ra);
    LOG_INFO("flowmond", "stats bridge: watching for IPC channel '%s'",
             STATS_BRIDGE_CHANNEL);

    /* ── IPC dashboard JSON bridge: subscribe to full JSON from monitor_node ── */
    pthread_t dashboard_reconnect_thread;
    pthread_create(&dashboard_reconnect_thread, NULL, dashboard_bridge_reconnect_fn, ms);
    LOG_INFO("flowmond", "dashboard bridge: watching for IPC channel '%s'",
             DASHBOARD_BRIDGE_CHANNEL);

    /* ── 文件桥接: 轮询 /tmp/flow_topology.json (standalone 兼容回退) ── */
    pthread_t file_watcher_thread;
    pthread_create(&file_watcher_thread, NULL, dashboard_file_watcher_fn, ms);
    LOG_INFO("flowmond", "file bridge: watching %s", flowengine_state_file());

    /* ── 告警规则 ── */
    AlertRule rules[] = {
        { .name = "default", .max_drop_rate = 10, .max_latency_us = 5000, .max_node_offline_sec = 30 },
    };

    /* ── 主循环 ── */
    LOG_INFO("flowmond", "running (Ctrl+C to stop)");
    while (g_running) {
        sleep(5);
        check_alerts(bus, rules, 1);

        /* Print status summary */
        uint64_t pub, del, drop;
        message_bus_get_stats(bus, &pub, &del, &drop);
        TopicStats tstats[32];
        int nt = message_bus_get_all_topic_stats(bus, tstats, 32);
        const TopologyGraph* topo = discovery_get_topology(dm);

        uint32_t remote_topics = 0;
        uint64_t remote_pub = 0, remote_del = 0, remote_drop = 0;
        monitor_server_get_remote_stats_summary(ms, &remote_topics,
                                                &remote_pub, &remote_del, &remote_drop);

        printf("[flowmond] topics=%u (local=%d remote=%u) nodes=%u pub=%lu del=%lu drop=%lu\n",
               (unsigned)(nt + remote_topics), nt, (unsigned)remote_topics,
               topo ? topo->node_count : 0,
               (unsigned long)(pub + remote_pub),
               (unsigned long)(del + remote_del),
               (unsigned long)(drop + remote_drop));
    }

    /* ── 清理 ── */
    pthread_join(stats_reconnect_thread, NULL);
    pthread_join(dashboard_reconnect_thread, NULL);
    pthread_join(file_watcher_thread, NULL);
    monitor_server_stop(ms);
    monitor_server_destroy(ms);
    discovery_stop(dm);
    discovery_destroy(dm);
    message_bus_destroy(bus);
    log_shutdown();

    printf("[flowmond] stopped\n");
    return 0;
}
