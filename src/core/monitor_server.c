/**
 * monitor_server.c — 内嵌 HTTP 监控服务器 (cyber_monitor 等价物)
 *
 * 直接在 FlowEngine 进程内启动一个微型 HTTP 服务器，
 * 实时读取 message_bus 统计、discovery 拓扑、per-topic QoS 数据，
 * 通过 SSE (Server-Sent Events) 推送到浏览器。
 *
 * 无需外部 Python 进程，无需 JSON 文件中转。
 *
 * 用法:
 *   MonitorServer* ms = monitor_server_create(bus, discovery, 8800);
 *   monitor_server_start(ms);
 *   // 浏览器打开 http://localhost:8800
 *   // 实时看到: 拓扑图 + 帧监控 + 时序图 + QoS 表
 *   monitor_server_stop(ms);
 */

#include "monitor_server.h"
#include "message_bus.h"
#include "discovery.h"
#include "serializer.h"
#include "stats_bridge.h"
#include "clock_service.h"
#include "platform_paths.h"
#include "fp_env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <time.h>
#include <sys/time.h>
#include <errno.h>
#include <signal.h>
#include <sys/wait.h>
#ifndef _WIN32
#include <poll.h>
#endif

#include <limits.h>
#include <stdarg.h>
#include <stdint.h>

#include "health.h"
#include "monitor_freshness.h"
#include "dashboard_bridge.h"
#include <math.h>
#include "auto_tuner.h"
#include "clock_service.h"
#include <cjson/cJSON.h>
#ifdef FLOWENGINE_USE_ZLIB
#include <zlib.h>
#endif

#define MONITOR_MAX_CLIENTS       64
#define MONITOR_FALLBACK_INIT_CAP 16384   /* 兜底无缓存 JSON 的初始堆容量，按需倍增 */
#define MONITOR_MAX_REMOTE_SRCS   8
/* 请求头区（请求行+头+CRLFCRLF）上限 16KiB（R6：此前 4KiB，
 * 大 cookie 头合法请求被当畸形 403；超限回 431 点名，不伪装
 * 畸形）。body 上限与 read_post_body 各路由 max_size 的最大
 * 者（ops/run 16KiB）对齐：连接缓冲按 header+body 定容，
 * 一次 read 过读到的 pipelined 下一请求字节留在缓冲里喂
 * 下一轮（carryover，R6），不静默丢弃。 */
#define MONITOR_MAX_HEADER_BYTES  16384
#define MONITOR_MAX_BODY_BYTES    16384
#define MONITOR_CONN_BUF_BYTES    (MONITOR_MAX_HEADER_BYTES + \
                                   MONITOR_MAX_BODY_BYTES)
/* 新鲜度阈值单源：include/monitor_freshness.h（与 ③ 判死权威对账在该表）。
 * dashboard/remote stale 可经 env 覆盖（钳制范围见 monitor_server_create），
 * 默认值即表内常量。 */

/* ── Remote source entry (stats from another process via IPC) */
typedef struct {
    char        source_name[64];
    StatsPacket pkt;
    bool        valid;
    uint64_t    received_us;  /**< monotonic 有效锚点：接收时刻减生产者年龄，
                               *  死源过期按此算，不按最后一次被读的时刻 */
    double      producer_ts;  /**< 上一包有效生产者时刻（钳到接收时刻），
                               *  同源旧包回放不得盖新包/拉回锚点 */
} RemoteSource;
struct MonitorServer {
    MessageBus*       bus;
    DiscoveryManager* discovery;
    int               port;
    char              bind_addr[64];   /**< Listen address (default 127.0.0.1) */
    int               listen_fd;
    volatile bool     running;
    pthread_t         server_thread;
    char              html_path[512];  /**< Path to flowboard/index.html (empty = embedded) */
    /* Remote stats injected via IPC bridge */
    RemoteSource      remote[MONITOR_MAX_REMOTE_SRCS];
    int               remote_count;
    pthread_mutex_t   remote_mutex;
    /* Cached full dashboard JSON from monitor_node via IPC */
    char*             cached_json;
    size_t            cached_json_len;
    uint64_t          cached_json_time_us;  /**< monotonic 有效锚点 = 接收时刻
                                             *  减生产者年龄，age 按生产时刻算 */
    uint64_t          cached_json_version;  /**< bumped on every fresh dashboard payload */
    char              last_dashboard_self[64]; /**< 上一帧生产者 self（cached_mutex） */
    double            last_producer_ts;        /**< 上一帧有效生产者时刻（钳到接收
                                                 *  时刻，未来帧不毒化乱序门；全局
                                                 *  单调，异 self 同样受约束） */
    int               last_degrade_level;      /**< 快照 metrics.degrade.level，
                                                 *  -1=快照未带（未知，cached_mutex） */
    int               last_degrade_timed_out;  /**< degrade.timed_out_count，-1=未知 */
    int               last_degrade_node_count; /**< degrade.node_count，-1=未知 */
    bool              last_degrade_consistent; /**< degrade 帧内对账（R4）：
                                                 *  nodes[] 长度==node_count、
                                                 *  timed_out 计数==timed_out_count、
                                                 *  active 与 level 一致 */
    pthread_mutex_t   cached_mutex;
    pthread_cond_t    cached_cond;           /**< signaled when cached_json_version changes */
    /* Count of in-flight per-connection handler threads (e.g. SSE streams).
     * Used so shutdown can wait for them to drain before the struct is freed. */
    volatile int      active_clients;
    pthread_mutex_t   client_mutex;
    /* Timestamps for IPC data freshness (used by reconnect logic in flowmond) */
    uint64_t          last_dashboard_data_us;
    uint64_t          last_stats_data_us;
    /* IPC subscriber health reported by flowmond bridges (⑦
     * visibility for ① drop/degraded state; guarded by
     * freshness_mutex). */
    uint64_t          ipc_drop_count;
    uint64_t          ipc_reconnect_count;
    bool              ipc_degraded;
    MonitorFreshnessStats fresh_stats;  /**< 拒收/过期计数（freshness_mutex） */
    double            dashboard_stale_sec;  /**< 默认 MONITOR_DASHBOARD_STALE_SEC */
    char              control_token[128];   /**< FLOWMOND_CONTROL_TOKEN，空=未设 */
    bool              control_token_invalid;/**< env token 超长：显式 fail-closed，
                                              *  不静默截断成另一个 token */
    bool              bind_is_loopback;     /**< 默认防线：只绑 loopback */
    double            exec_timeout_sec;     /**< exec 子进程上界（单源表） */
    volatile int      exec_inflight;        /**< exec 并发计数（atomic） */
    /* sim/run demo 单实例守卫按 MonitorServer 实例记账（R6：
     * 此前进程全局单槽，多实例时停一个回收另一个的 demo、
     * 第二个实例 sim/run 被误 409）。route_demo_pid>0 表示
     * 本实例已 fork 的 demo 进程组组长（setsid），停服时
     * route_demo_stop 整组回收。 */
    pthread_mutex_t   route_demo_mutex;
    pid_t             route_demo_pid;
    pthread_mutex_t   freshness_mutex;
};

/* ── 新鲜度/控制面小工具 ─────────────────────────────────── */

/* env 秒数覆盖，钳制防把新鲜度调没：非法/越界/尾随垃圾回默认值
 * 并出声（"5abc" 不许照收成 5，配置写错必须可见）。 */
static double env_sec_clamped(const char* name, double def, double lo, double hi) {
    const char* v = getenv(name);
    if (!v || !v[0]) return def;
    char* end = NULL;
    double d = strtod(v, &end);
    if (end != v) {
        while (*end == ' ' || *end == '\t') end++;
    }
    if (end == v || *end != '\0' || !isfinite(d) || d < lo || d > hi) {
        fprintf(stderr, "[monitor_server] WARN: %s='%s' 非法（须为 %g..%g 的纯数字），"
                "回默认 %g\n", name, v, lo, hi, def);
        return def;
    }
    return d;
}

static bool addr_is_loopback(const char* a) {
    return a && (strcmp(a, "127.0.0.1") == 0 || strcmp(a, "::1") == 0 ||
                 strcmp(a, "localhost") == 0 ||
                 strncmp(a, "127.", 4) == 0);
}

/* 计数自增（freshness_mutex 域）。锁序约定：cached/remote -> freshness，
 * 本函数只拿 freshness，调用方不得已持 freshness 时再拿 cached/remote。 */
static void fresh_bump(MonitorServer* ms, uint64_t* field) {
    pthread_mutex_lock(&ms->freshness_mutex);
    (*field)++;
    pthread_mutex_unlock(&ms->freshness_mutex);
}

static MonitorFreshnessStats fresh_snapshot(MonitorServer* ms) {
    pthread_mutex_lock(&ms->freshness_mutex);
    MonitorFreshnessStats st = ms->fresh_stats;
    pthread_mutex_unlock(&ms->freshness_mutex);
    return st;
}

/* readiness 明细：新鲜度 + 快照自报 degrade。ready 证明数据
 * 新鲜且节点无降级，不只是生产者活着（见 monitor_server.h）。 */
typedef struct {
    bool        ready;
    bool        dashboard_ready;
    double      dashboard_age_sec;
    int         degrade_level;    /**< -1=快照未带 degrade（未知） */
    int         degrade_timed_out;
    int         degrade_node_count;
    bool        degrade_consistent;
    bool        ipc_degraded;
    const char* reason;
} ReadinessDetail;

static ReadinessDetail readiness_snapshot(MonitorServer* ms) {
    ReadinessDetail d;
    memset(&d, 0, sizeof(d));
    d.dashboard_age_sec = 1e9;
    d.degrade_level = -1;
    d.degrade_timed_out = -1;
    d.degrade_node_count = -1;
    d.reason = "no_dashboard";
    if (!ms) return d;
    pthread_mutex_lock(&ms->freshness_mutex);
    d.ipc_degraded = ms->ipc_degraded;
    pthread_mutex_unlock(&ms->freshness_mutex);
    /* age 锚点与 degrade 三字段同锁同帧读（cached 域），不跨锁
     * 撕裂出「新锚点配旧 degrade」的单拍误判（R3）。 */
    pthread_mutex_lock(&ms->cached_mutex);
    uint64_t last = ms->cached_json ? ms->cached_json_time_us : 0;
    d.degrade_level = ms->last_degrade_level;
    d.degrade_timed_out = ms->last_degrade_timed_out;
    d.degrade_node_count = ms->last_degrade_node_count;
    d.degrade_consistent = ms->last_degrade_consistent;
    pthread_mutex_unlock(&ms->cached_mutex);
    if (last) {
        uint64_t now = clock_now_monotonic_wall_us();
        d.dashboard_age_sec = now > last
            ? (double)(now - last) / 1000000.0 : 0.0;
    }
    d.dashboard_ready = d.dashboard_age_sec <= ms->dashboard_stale_sec;
    if (!d.dashboard_ready) {
        d.reason = last ? "dashboard_stale" : "no_dashboard";
    } else if (d.degrade_level > 0) {
        d.reason = "degrade_active";
    } else if (d.degrade_timed_out > 0) {
        d.reason = "nodes_timed_out";
    } else if (d.degrade_level < 0 || d.degrade_timed_out < 0 ||
               d.degrade_node_count <= 0) {
        /* degrade 未知 fail-closed（R3）：快照不带 degrade、只带
         * 部分字段、或 supervisor 表为空（node_count==0，无任何
         * 节点证据）都不许 ready——省略字段不能换 ready。仓内
         * 生产者 monitor_node 恒带完整三字段，无兼容代价；
         * bag_demo 回放无 degrade，如实 not_ready。 */
        d.reason = "degrade_unknown";
    } else if (!d.degrade_consistent) {
        /* 帧内自相矛盾（R4）：三字段齐全但 degrade.nodes[]
         * 长度/timed_out 计数/active 与汇总字段对不上——
         * ready 宣称「节点无降级」须与同帧证据自洽，矛盾帧
         * 接受展示但不 ready。顶层 nodes[] 是拓扑节点集，与
         * supervisor 表不是同一集合，不拿它对账。 */
        d.reason = "degrade_inconsistent";
    } else {
        d.ready = true;
        d.reason = "ok";
    }
    return d;
}

static uint64_t rejected_total(const MonitorFreshnessStats* st) {
    return st->dashboard_rejected_non_json + st->dashboard_rejected_schema +
           st->dashboard_rejected_stale_producer +
           st->dashboard_rejected_out_of_order + st->remote_rejected;
}

/* ── File read helper ────────────────────────────────────── */

static char* read_file(const char* path, size_t* out_len) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0) { fclose(f); return NULL; }
    char* buf = (char*)malloc((size_t)len + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)len, f);
    fclose(f);
    buf[n] = '\0';
    if (out_len) *out_len = n;
    return buf;
}

static char* path_last_sep(char* path) {
    char* slash = strrchr(path, '/');
#if defined(_WIN32)
    char* bslash = strrchr(path, '\\');
    if (!slash || (bslash && bslash > slash)) slash = bslash;
#endif
    return slash;
}

/* ── SSE 数据生成 (flowboard 兼容格式) ────────────────── */

/* Grow heap buffer *buf to hold at least `needed` bytes without shrinking on reuse. */
static bool ensure_heap_buf(char** buf, size_t* cap, size_t needed) {
    if (*buf && *cap >= needed) return true;
    size_t new_cap = *cap ? *cap : 4096;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = needed;
            break;
        }
        new_cap *= 2;
    }
    char* grown = (char*)realloc(*buf, new_cap);
    if (!grown) return false;
    *buf = grown;
    *cap = new_cap;
    return true;
}

static bool appendf_dyn(char** buf, size_t* cap, size_t* off, const char* fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        return false;
    }
    if (!ensure_heap_buf(buf, cap, *off + (size_t)need + 1)) {
        va_end(ap2);
        return false;
    }
    vsnprintf(*buf + *off, *cap - *off, fmt, ap2);
    va_end(ap2);
    *off += (size_t)need;
    return true;
}

/**
 * Build dashboard JSON from cached data (from monitor_node) into heap buffer (*buf).
 * Wraps cached JSON objects with source/stale/age_sec fields without size truncation.
 * @return Length written to *buf (> 0), or 0 if no cache available / OOM.
 */
static size_t build_cached_dashboard_json_dyn(MonitorServer* ms, char** buf, size_t* cap) {
    if (!ms || !buf || !cap) return 0;

    pthread_mutex_lock(&ms->cached_mutex);
    size_t ret = 0;
    if (ms->cached_json && ms->cached_json_len > 1) {
        uint64_t now_us = clock_now_monotonic_wall_us();
        uint64_t age_us = (now_us > ms->cached_json_time_us)
                          ? now_us - ms->cached_json_time_us : 0;
        double age_sec = (double)age_us / 1000000.0;
        bool stale = (age_sec > ms->dashboard_stale_sec);

        /* Only drop the cache entirely once it is *very* old (pipeline truly
         * stopped). A brief IPC hiccup (a few late dashboard packets) used to
         * fall straight through to the local-bus data, which — in a standalone
         * flowmond process — is essentially empty. The node list would collapse
         * and re-expand on the next fresh packet, producing the visible
         * "flicker" in multi-process mode. Instead we keep serving the last
         * known-good frame, flagged stale, so the topology stays stable and the
         * front-end shows a "● stale" badge rather than blanking out. */
        if (age_sec <= (double)MONITOR_DASHBOARD_DROP_SEC) {
            const char* start = ms->cached_json;
            const char* end = ms->cached_json + ms->cached_json_len;
            while (start < end &&
                   (*start == ' ' || *start == '\n' || *start == '\r' || *start == '\t')) {
                start++;
            }
            if (start < end && *start == '{') {
                /* Inject source/stale/age_sec right after the opening '{' */
                const char* src = stale ? "stale" : "live";
                pthread_mutex_lock(&ms->freshness_mutex);
                uint64_t ipc_drops = ms->ipc_drop_count;
                uint64_t ipc_reconnects = ms->ipc_reconnect_count;
                bool ipc_degraded = ms->ipc_degraded;
                MonitorFreshnessStats fst = ms->fresh_stats;
                pthread_mutex_unlock(&ms->freshness_mutex);
                char prefix[320];
                int plen = snprintf(prefix, sizeof(prefix),
                    "{\"source\":\"%s\",\"stale\":%s,\"age_sec\":%.1f,"
                    "\"ipc_drop_count\":%lu,\"ipc_reconnects\":%lu,"
                    "\"ipc_degraded\":%s,\"rejected_payloads\":%lu,",
                    src, stale ? "true" : "false", age_sec,
                    (unsigned long)ipc_drops, (unsigned long)ipc_reconnects,
                    ipc_degraded ? "true" : "false",
                    (unsigned long)rejected_total(&fst));
                const char* body = start + 1;
                size_t body_len = (size_t)(end - body);
                if (plen > 0 && (size_t)plen < sizeof(prefix)) {
                    size_t total_len = (size_t)plen + body_len;
                    if (ensure_heap_buf(buf, cap, total_len + 1)) {
                        memcpy(*buf, prefix, (size_t)plen);
                        memcpy(*buf + plen, body, body_len);
                        (*buf)[total_len] = '\0';
                        ret = total_len;
                    }
                }
            } else {
                size_t copy_len = ms->cached_json_len;
                if (ensure_heap_buf(buf, cap, copy_len + 1)) {
                    memcpy(*buf, ms->cached_json, copy_len);
                    (*buf)[copy_len] = '\0';
                    ret = copy_len;
                }
            }
        }
    }
    pthread_mutex_unlock(&ms->cached_mutex);
    return ret;
}

/**
 * Write a JSON-safe copy of src to dst (max dst_sz bytes).
 * Non-printable / control characters are replaced with '?'.
 */
static int json_safe_str(char* dst, size_t dst_sz, const char* src) {
    if (!dst || dst_sz == 0) return 0;
    size_t j = 0;
    for (const char* p = src; p && *p && j + 1 < dst_sz; p++) {
        unsigned char c = (unsigned char)*p;
        dst[j++] = (c >= 0x20 && c != '"' && c != '\\') ? (char)c : '?';
    }
    dst[j] = '\0';
    return (int)j;
}

static size_t build_sse_json_dyn(MonitorServer* ms, char** buf, size_t* cap) {
    /* Only serve cached dashboard JSON when it's fresh.
     * Stale cache means the pipeline stopped → fall through to local bus data. */
    size_t cached_len = build_cached_dashboard_json_dyn(ms, buf, cap);
    if (cached_len > 0) return cached_len;

    if (!ensure_heap_buf(buf, cap, MONITOR_FALLBACK_INIT_CAP)) return 0;

    /* Fallback: build from local bus + discovery */
    MessageBus* bus = ms->bus;
    DiscoveryManager* dm = ms->discovery;

    uint64_t pub, del, drop;
    message_bus_get_stats(bus, &pub, &del, &drop);

    /* Local topic stats */
    TopicStats tstats[32];
    int nt = message_bus_get_all_topic_stats(bus, tstats, 32);

    /* Compute avg latency from local topics */
    uint64_t lat_total = 0, lat_count = 0;
    for (int i = 0; i < nt; i++) {
        if (tstats[i].deliver_count > 0) {
            lat_total += tstats[i].total_latency_us;
            lat_count += tstats[i].deliver_count;
        }
    }

    char safe[128], safe2[128];
    size_t off = 0;
    /* Local fallback is explicitly marked: consumers must never
     * mistake the empty local view for live pipeline data. */
    pthread_mutex_lock(&ms->freshness_mutex);
    uint64_t ipc_drops = ms->ipc_drop_count;
    uint64_t ipc_reconnects = ms->ipc_reconnect_count;
    bool ipc_degraded = ms->ipc_degraded;
    MonitorFreshnessStats fst = ms->fresh_stats;
    pthread_mutex_unlock(&ms->freshness_mutex);
    if (!appendf_dyn(buf, cap, &off,
            "{\"self\":\"flowmond\",\"source\":\"local-fallback\","
            "\"stale\":true,\"ipc_drop_count\":%lu,"
            "\"ipc_reconnects\":%lu,\"ipc_degraded\":%s,"
            "\"rejected_payloads\":%lu,",
            (unsigned long)ipc_drops, (unsigned long)ipc_reconnects,
            ipc_degraded ? "true" : "false",
            (unsigned long)rejected_total(&fst))) return 0;

    /* Nodes + endpoints from discovery topology */
    TopologyGraph topo;
    const TopologyGraph* g = NULL;
    if (dm && discovery_copy_topology(dm, &topo) == 0) {
        g = &topo;
    }
    if (g && g->node_count > 0) {
        appendf_dyn(buf, cap, &off, "\"nodes\":[");
        for (uint32_t ni = 0; ni < g->node_count; ni++) {
            const NodeInfo* n = &g->nodes[ni];
            json_safe_str(safe, sizeof(safe), n->name);
            appendf_dyn(buf, cap, &off,
                "%s{\"name\":\"%s\",\"pid\":%u,\"alive\":%s,\"topics\":[",
                ni > 0 ? "," : "", safe, n->pid,
                n->alive ? "true" : "false");
            for (uint32_t tj = 0; tj < n->topic_count; tj++) {
                json_safe_str(safe, sizeof(safe), n->topics[tj].topic);
                appendf_dyn(buf, cap, &off,
                    "%s{\"topic\":\"%s\",\"freq\":%.1f}",
                    tj > 0 ? "," : "", safe,
                    n->topics[tj].frequency_hz);
            }
            appendf_dyn(buf, cap, &off, "]}");
        }
        appendf_dyn(buf, cap, &off, "],");

        /* endpoints */
        appendf_dyn(buf, cap, &off, "\"endpoints\":[");
        int ep_count = 0;
        for (uint32_t ni = 0; ni < g->node_count; ni++) {
            const NodeInfo* n = &g->nodes[ni];
            for (uint32_t tj = 0; tj < n->topic_count; tj++) {
                const char* role = (n->topics[tj].capabilities & 0x01) ? "pub" : "sub";
                json_safe_str(safe, sizeof(safe), n->name);
                json_safe_str(safe2, sizeof(safe2), n->topics[tj].topic);
                appendf_dyn(buf, cap, &off,
                    "%s{\"node\":\"%s\",\"topic\":\"%s\","
                    "\"role\":\"%s\",\"type_id\":\"0x00000000\",\"freq\":%.1f}",
                    ep_count > 0 ? "," : "",
                    safe, safe2, role,
                    n->topics[tj].frequency_hz);
                ep_count++;
            }
        }
        appendf_dyn(buf, cap, &off, "],");
    } else {
        appendf_dyn(buf, cap, &off, "\"nodes\":[],\"endpoints\":[],");
    }

    /* metrics wrapper */
    appendf_dyn(buf, cap, &off, "\"metrics\":{");

    /* bus */
    appendf_dyn(buf, cap, &off, "\"bus\":{\"published\":%lu,\"delivered\":%lu,\"dropped\":%lu},",
        (unsigned long)pub, (unsigned long)del, (unsigned long)drop);

    /* transport / scheduler / latency
     * 注意：这是 pipeline 停止时的本地兜底路径，没有 Scheduler 句柄，
     * 也不聚合分位延迟。只报真实可得的量（local_pub、avg 延迟），
     * 其余不编造：scheduler.mode 报 "unknown"（而非写死 CHOREO——现在
     * mode 可配置，写死即撒谎），分位延迟省略字段。 */
    appendf_dyn(buf, cap, &off, "\"transport\":{\"local_pub\":%lu,\"remote_pub\":0},",
        (unsigned long)pub);
    uint64_t avg_latency = lat_count > 0 ? lat_total / lat_count : 0;
    appendf_dyn(buf, cap, &off,
        "\"scheduler\":{\"tasks\":0,\"mode\":\"unknown\"},"
        "\"latency\":{\"avg_us\":%lu},",
        (unsigned long)avg_latency);

    /* topics (local + remote) */
    appendf_dyn(buf, cap, &off, "\"topics\":[");
    int total = 0;
    for (int i = 0; i < nt; i++) {
        uint64_t lat = tstats[i].deliver_count > 0
            ? tstats[i].total_latency_us / tstats[i].deliver_count : 0;
        json_safe_str(safe, sizeof(safe), tstats[i].topic);
        appendf_dyn(buf, cap, &off,
            "%s{\"topic\":\"%s\",\"source\":\"local\","
            "\"pub\":%lu,\"del\":%lu,\"drop\":%lu,"
            "\"lat_us\":%lu,\"p50_us\":%lu,\"p99_us\":%lu,"
            "\"freq\":%.1f,\"subs\":%u,"
            "\"deadline_violations\":%lu,"
            "\"qos_depth\":%u,\"qos_reliability\":\"%s\""
            "}",
            total > 0 ? "," : "", safe,
            (unsigned long)tstats[i].publish_count,
            (unsigned long)tstats[i].deliver_count,
            (unsigned long)tstats[i].drop_count,
            (unsigned long)lat,
            (unsigned long)tstats[i].p50_latency_us,
            (unsigned long)tstats[i].p99_latency_us,
            tstats[i].frequency_hz,
            tstats[i].subscriber_count,
            (unsigned long)tstats[i].deadline_violations,
            tstats[i].qos.depth,
            tstats[i].qos.reliability == QOS_RELIABLE ? "reliable" : "best_effort");
        total++;
    }

    /* Remote topic stats (from other processes via IPC bridge)。
     * 死源过期：超过 remote stale 阈值无新包的源不再展示并计
     * remote_expired（只计一次，valid 清除后不再重复）。 */
    pthread_mutex_lock(&ms->remote_mutex);
    uint64_t remote_now_us = clock_now_monotonic_wall_us();
    /* 阈值每轮扫描取一次快照（R5）：循环内逐源现读 env，
     * 并发 setenv 时同轮不同源可用不同阈值判过期。 */
    const double remote_stale_sec = monitor_remote_stats_stale_sec();
    for (int r = 0; r < ms->remote_count; r++) {
        RemoteSource* src = &ms->remote[r];
        if (!src->valid) continue;
        double src_age = remote_now_us > src->received_us
            ? (double)(remote_now_us - src->received_us) / 1000000.0 : 0.0;
        if (src_age > remote_stale_sec) {
            src->valid = false;
            fresh_bump(ms, &ms->fresh_stats.remote_expired);
            continue;
        }
        uint32_t n_topics = src->pkt.topic_count;
        if (n_topics > STATS_BRIDGE_MAX_TOPICS) n_topics = STATS_BRIDGE_MAX_TOPICS;
        for (uint32_t i = 0; i < n_topics; i++) {
            const RemoteTopicStat* t = &src->pkt.topics[i];
            uint64_t lat = t->deliver_count > 0
                ? t->total_latency_us / t->deliver_count : 0;
            json_safe_str(safe, sizeof(safe), t->topic);
            json_safe_str(safe2, sizeof(safe2), src->source_name);
            appendf_dyn(buf, cap, &off,
                "%s{\"topic\":\"%s\",\"source\":\"%s\","
                "\"pub\":%lu,\"del\":%lu,\"drop\":%lu,"
                "\"lat_us\":%lu,\"p50_us\":%lu,\"p99_us\":%lu,"
                "\"freq\":%.1f,\"subs\":%u,"
                "\"deadline_violations\":%lu}",
                total > 0 ? "," : "", safe, safe2,
                (unsigned long)t->publish_count,
                (unsigned long)t->deliver_count,
                (unsigned long)t->drop_count,
                (unsigned long)lat,
                (unsigned long)t->p50_latency_us,
                (unsigned long)t->p99_latency_us,
                t->frequency_hz,
                t->subscriber_count,
                (unsigned long)t->deadline_violations);
            total++;
        }
    }
    pthread_mutex_unlock(&ms->remote_mutex);

    /* Close topics + scene + road_network + metrics + top-level（**五**层，别数漏：
     * 2026-10-24 实测这段原本只闭合到 metrics，根对象留了个开口 ——
     * /api/topology 的兜底 body 只有 489 字节且缺最后一个 '}'，任何客户端
     * json.loads 都会在 EOF 报 "Expecting ',' delimiter"；SSE 的 data: 帧走的是
     * 同一个函数，管线停时同样吐非法 JSON）。判据见 tests/test_monitor_http_integrity.py。
     * pipeline 停止时无真实场景数据 —— 发空场景（前端显示"无数据"），
     * 而不是编造一条 2000m 高架路网（会渲染成一条根本不存在的路）。 */
    if (!appendf_dyn(buf, cap, &off, "],"
        "\"sysmon\":{},"
        "\"vehicle\":{},"
        "\"scene\":{\"entities\":[],"
        "\"ego\":{\"x\":0,\"y\":0,\"heading\":0,\"speed\":0},"
        "\"road_network\":{\"edges\":[]}}}}")) {
        return 0;
    }
    return off;
}

/* ── HTTP 响应 ──────────────────────────────────────────── */

/* 定义在下方（SSE 段附近）。响应路径要在它之前用它 —— 裸 write 丢返回值
 * 会把大 body 静默截断，见 send_response 注释。 */
static int safe_write(int fd, const void* buf, size_t len);

static void send_response_ka(int fd, const char* status,
                             const char* content_type, const char* body,
                             bool keep_alive) {
    int body_len = body ? (int)strlen(body) : 0;
    char header[512];
    int hl = snprintf(header, sizeof(header),
        "HTTP/1.1 %s\r\n"
        "Content-Type: %s\r\n"
        "Cache-Control: no-cache\r\n"
        "Content-Length: %d\r\n"
        "Connection: %s\r\n"
        "\r\n",
        status, content_type, body_len,
        keep_alive ? "keep-alive" : "close");
    /* safe_write 而不是裸 write：裸 write 在发送缓冲填满时**只写一部分就返回**，
     * 返回值又在这里被丢掉 → 响应被静默截断（Content-Length 说 N，实际发 M<N），
     * keep-alive 复用下客户端会把**下一个响应**的字节当成这次 body 的尾巴，
     * 表现为"合法 JSON 前缀 + 垃圾尾巴 + 解析失败"。本文件 SSE 路径一直用
     * safe_write，HTTP 响应路径漏了 —— 见 docs/FAILURE_MODES.md §4 最后两行。 */
    if (safe_write(fd, header, (size_t)hl) != 0) return;
    if (body && body_len > 0) safe_write(fd, body, (size_t)body_len);
}

/* 默认 close 口径（guard/畸形/错误面）：Connection 头与实际
 * 关连接一致，不许头说 close 还偷偷复用、或头说 keep-alive
 * 实际关（R6 pipelining 前 POST 全走此口径并关连接）。 */
static void send_response(int fd, const char* status, const char* content_type,
                          const char* body) {
    send_response_ka(fd, status, content_type, body, false);
}

/* ── P1-4: gzip + keep-alive + 路径分级缓存 ──────────────────
 *
 * 旧 send_response 每个静态资源都 Connection: close，60+ ES module 各自
 * TCP 握手；Cache-Control: no-cache 让 vendor/three* 永变资源每次重下；
 * 全文件无 gzip，three.module.js 1243KB 裸传。本扩展解决三件事：
 *
 * 1) keep_alive=true → Connection: keep-alive，调用者负责在同一 socket
 *    上循环读下一请求（见 handle_client 的 keep-alive 循环）。
 * 2) cache_control 显式传入：vendor/models → immutable；index.html/js → no-cache。
 * 3) allow_gzip=true 且客户端 Accept-Encoding 含 gzip → 压缩 body。
 *    仅当压缩后更小（至少省 32B）才用 gzip，避免对小文件反效果。
 *
 * SSE 路径绝对不走此函数 —— 压缩会缓冲实时数据，重现 "Waiting for data"。
 */
static char* gzip_compress(const char* body, int body_len, int* out_len) {
#ifdef FLOWENGINE_USE_ZLIB
    if (!body || body_len <= 0) return NULL;
    /* compress2 输出 zlib 格式，但浏览器按 Content-Encoding: gzip
     * 解压时要求真正的 gzip 格式（1f8b 头 + CRC32）。改用 deflateInit2
     * 的 16+15 window bits 输出 gzip 格式，与 HTTP header 一致。 */
    z_stream strm;
    memset(&strm, 0, sizeof(strm));
    int rc = deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                          15 + 16, 8, Z_DEFAULT_STRATEGY);
    if (rc != Z_OK) return NULL;
    uLong bound = deflateBound(&strm, (uLong)body_len);
    char* buf = (char*)malloc(bound);
    if (!buf) { deflateEnd(&strm); return NULL; }
    strm.next_in   = (Bytef*)body;
    strm.avail_in  = (uInt)body_len;
    strm.next_out  = (Bytef*)buf;
    strm.avail_out = (uInt)bound;
    rc = deflate(&strm, Z_FINISH);
    if (rc != Z_STREAM_END) {
        free(buf); deflateEnd(&strm); return NULL;
    }
    *out_len = (int)strm.total_out;
    deflateEnd(&strm);
    return buf;
#else
    (void)body; (void)body_len; (void)out_len;
    return NULL;
#endif
}

/* 路径分级缓存策略：
 *   /tools/flowboard/vendor*     → 三方库永不变 → immutable
 *   /tools/d3.v7.min.js          → 永不变 → immutable
 *   /index.html, /js*, /css*     → 开发热更新 → no-cache
 *   /api*                        → 实时数据 → no-cache
 *   /tools/flowboard/models*     → 开发期会重新生成（gen_models.py 改模型
 *     后必须让浏览器重拉）→ no-cache。2026-07-31 曾标 immutable 导致模型
 *     左右修复后用户浏览器一直用旧的缓存模型、转向灯仍反。
 */
static const char* cache_control_for_path(const char* path) {
    if (!path) return "no-cache";
    if (strstr(path, "/vendor/") ||
        strstr(path, "d3.v7.min.js") ||
        strstr(path, "three.min.js")) {
        return "public, max-age=31536000, immutable";
    }
    return "no-cache";
}

/* 扩展响应：keep-alive + 自定义 Cache-Control + 可选 gzip。
 * SSE 不走此函数。bytes 允许 glTF 的 .bin/WebP 等含 NUL 的资源。 */
static void send_response_full_bytes(int fd, const char* status, const char* content_type,
                                      const char* body, size_t body_size, bool keep_alive,
                                      const char* cache_control,
                                      bool allow_gzip, const char* accept_encoding) {
    int body_len = body_size > (size_t)INT_MAX ? INT_MAX : (int)body_size;
    char* gz_body = NULL;
    int gz_len = 0;
    const char* enc_header = "";
    const char* actual_body = body;
    int actual_body_len = body_len;

    if (allow_gzip && body_len > 256 &&
        accept_encoding && strcasestr(accept_encoding, "gzip")) {
        gz_body = gzip_compress(body, body_len, &gz_len);
        if (gz_body && gz_len < body_len - 32) {
            actual_body = gz_body;
            actual_body_len = gz_len;
            enc_header = "Content-Encoding: gzip\r\n";
        } else if (gz_body) {
            free(gz_body);
            gz_body = NULL;
        }
    }

    char header[768];
    int hl = snprintf(header, sizeof(header),
        "HTTP/1.1 %s\r\n"
        "Content-Type: %s\r\n"
        "Cache-Control: %s\r\n"
        "%s"
        "Content-Length: %d\r\n"
        "Connection: %s\r\n"
        "\r\n",
        status, content_type,
        cache_control ? cache_control : "no-cache",
        enc_header,
        actual_body_len,
        keep_alive ? "keep-alive" : "close");
    if (safe_write(fd, header, (size_t)hl) != 0) {
        if (gz_body) free(gz_body);
        return;
    }
    if (actual_body && actual_body_len > 0)
        safe_write(fd, actual_body, (size_t)actual_body_len);
    if (gz_body) free(gz_body);
}

static void send_response_full(int fd, const char* status, const char* content_type,
                                const char* body, bool keep_alive,
                                const char* cache_control,
                                bool allow_gzip, const char* accept_encoding) {
    send_response_full_bytes(fd, status, content_type, body,
                             body ? strlen(body) : 0, keep_alive,
                             cache_control, allow_gzip, accept_encoding);
}

/* ── SSE 流 ──────────────────────────────────────────────── */

/**
 * Safe write wrapper: handles EPIPE (client disconnected) and EAGAIN
 * (socket buffer full). Returns -1 on fatal error, 0 on success.
 * EPIPE is the normal case when a browser tab closes the SSE connection
 * — we should not SIGPIPE or log-spam on it.
 */
static int safe_write(int fd, const void* buf, size_t len) {
    const char* p = (const char*)buf;
    size_t remaining = len;
    while (remaining > 0) {
        ssize_t w = write(fd, p, remaining);
        if (w > 0) {
            p += w;
            remaining -= (size_t)w;
        } else if (w == 0) {
            return -1;  /* EOF — client closed */
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                /* Socket buffer full; brief yield and retry */
                usleep(1000);
                continue;
            }
            /* EPIPE, ECONNRESET, etc. — client disconnected, normal */
            return -1;
        }
    }
    return 0;
}

/**
 * Flatten a JSON payload to a single line, in place.
 *
 * SSE frames are line-delimited: a raw '\n' inside the payload terminates the
 * "data:" line, and EventSource silently drops every following line as an
 * unknown field. The cached dashboard JSON is pretty-printed (cJSON_Print in
 * monitor_node), so without this the browser receives only the first line —
 * the 45-byte "{"source":...,"age_sec":0.0," prefix — and the dashboard/3D
 * view starves ("Waiting for data"). Raw \n/\r/\t bytes in serialized JSON
 * are always structural whitespace (cJSON escapes them inside strings), so
 * stripping them is lossless.
 */
static size_t sse_flatten_payload(char* s) {
    char* wr = s;
    for (char* rd = s; *rd; rd++) {
        if (*rd != '\n' && *rd != '\r' && *rd != '\t') *wr++ = *rd;
    }
    *wr = '\0';
    return (size_t)(wr - s);
}

static void serve_json_snapshot(int fd, MonitorServer* ms,
                                bool keep_alive, const char* accept_encoding) {
    char* buf = NULL;
    size_t cap = 0;
    size_t len = build_sse_json_dyn(ms, &buf, &cap);
    if (buf && len > 0) {
        send_response_full_bytes(fd, "200 OK", "application/json", buf, len,
                                 keep_alive, "no-cache", true, accept_encoding);
    } else {
        send_response_full(fd, "500 Internal Server Error", "application/json",
                           "{\"error\":\"out of memory\"}",
                           keep_alive, "no-cache", false, accept_encoding);
    }
    free(buf);
}

static void handle_sse(int fd, MonitorServer* ms) {
    const char* sse_header =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n"
        "\r\n";
    if (safe_write(fd, sse_header, strlen(sse_header)) != 0) return;

    char* payload = NULL;
    size_t payload_cap = 0;
    char* frame = NULL;
    size_t frame_cap = 0;
    /* ── 事件驱动 SSE 推送 (条件变量) ──────────────────────────
     * 旧代码用 usleep(500000) 轮询，即使 monitor_node 以 10Hz 产出数据，
     * 浏览器也只能以 2Hz 收到——这是节点界面 "一卡一卡" 的首要根因。
     *
     * 新方案：dashboard_bridge 收到新 JSON 时通过 cached_cond 唤醒 SSE 线程，
     * 数据到达后 50ms 内即可推送到浏览器。空闲时 50ms 超时用于心跳检测。
     * 堆缓冲按 payload 实际长度倍增并跨帧复用，避免 >128KB 截断及大栈帧溢出。 */
    uint64_t last_version  = 0;
    uint64_t last_send_us  = clock_now_monotonic_wall_us();

    while (ms->running) {
        pthread_mutex_lock(&ms->cached_mutex);
        uint64_t version = ms->cached_json_version;

        if (version != last_version) {
            /* 新数据到达：立即构建并推送 */
            pthread_mutex_unlock(&ms->cached_mutex);

            size_t plen = build_sse_json_dyn(ms, &payload, &payload_cap);
            if (plen > 0) {
                plen = sse_flatten_payload(payload);
                size_t flen = 6 + plen + 2;
                if (ensure_heap_buf(&frame, &frame_cap, flen + 1)) {
                    memcpy(frame, "data: ", 6);
                    memcpy(frame + 6, payload, plen);
                    memcpy(frame + 6 + plen, "\n\n", 2);
                    frame[flen] = '\0';
                    if (safe_write(fd, frame, flen) != 0) break;
                    last_version = version;
                    last_send_us  = clock_now_monotonic_wall_us();
                } else {
                    usleep(50000);
                }
            } else {
                usleep(50000);
            }
        } else {
            /* 无新数据：等待条件变量信号，50ms 超时用于心跳 */
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 50000000;  /* 50ms */
            if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
            int ret = pthread_cond_timedwait(&ms->cached_cond, &ms->cached_mutex, &ts);
            /* timedwait 返回时已重新获取 mutex */

            uint64_t now_us = clock_now_monotonic_wall_us();
            if (ret == ETIMEDOUT) {
                /* 50ms 空闲超时 → 检查是否需要心跳 */
                uint64_t elapsed = now_us - last_send_us;
                if (elapsed > 10000000ULL) {  /* ~10s 无数据推送 → 保活 */
                    pthread_mutex_unlock(&ms->cached_mutex);
                    if (safe_write(fd, ": keep-alive\n\n", 14) != 0) break;
                    last_send_us = now_us;
                    continue;  /* 跳过 unlock，因为已经 unlock 了 */
                }
            }
            pthread_mutex_unlock(&ms->cached_mutex);
        }
    }

    free(payload);
    free(frame);
}

/* ── POST 请求体读取 ────────────────────────────────────── */

/* header_value 定义在 guard 段（下方），body 读取与 guard 必须
 * 同源读头：此前 strstr("Content-Length:") 大小写敏感、能在
 * 其它头值/body 里误匹配、atoi 吃尾随垃圾（"10abc" 当 10），
 * 与代理/浏览器的 CL 理解分叉是走私族形态（R5）。 */
static bool header_value(const char* req, const char* name,
                         char* out, size_t out_sz);

/* CL 严格十进制单源解析：纯数字、无符号/空格/逗号/尾随
 * 垃圾、无前导零（"010" 在个别代理按八进制理解，不留
 * 分叉），且 <= max_size。连接分帧（handle_client 算
 * carryover 消费长度）与 read_post_body 共用同一判据，
 * 不许两处口径漂移出走私面。CL=0 合法（body 长 0）。 */
static bool parse_content_length_value(const char* cl_buf, size_t max_size,
                                       size_t* out_len) {
    if (!cl_buf[0] || (cl_buf[0] == '0' && cl_buf[1] != '\0'))
        return false;
    size_t content_len = 0;
    for (const char* q = cl_buf; *q; q++) {
        if (*q < '0' || *q > '9') return false;
        content_len = content_len * 10 + (size_t)(*q - '0');
        if (content_len > max_size) return false;
    }
    *out_len = content_len;
    return true;
}

static char* read_post_body(int fd, const char* req, ssize_t req_len, size_t max_size) {
    char cl_buf[32];
    if (!header_value(req, "Content-Length", cl_buf, sizeof(cl_buf)))
        return NULL;
    /* 重复 CL / Transfer-Encoding 已在 guard 入口拒收。body
     * 已由 handle_client 按分帧预读进 req（R6），此处 fd
     * 直读只作兜底，读长恰为剩余 body、不多读下一请求。 */
    size_t content_len = 0;
    if (!parse_content_length_value(cl_buf, max_size, &content_len))
        return NULL;
    if (content_len == 0) return NULL;

    const char* body_start = strstr(req, "\r\n\r\n");
    if (!body_start) return NULL;
    body_start += 4;

    char* body = (char*)malloc(content_len + 1);
    if (!body) return NULL;

    size_t total = 0;
    size_t req_used = (size_t)(body_start - req);
    if (req_len > 0 && (size_t)req_len > req_used) {
        size_t already = (size_t)req_len - req_used;
        if (already > content_len) already = content_len;
        memcpy(body, body_start, already);
        total = already;
    }

    /* Loop to handle partial reads on sockets */
    while (total < content_len) {
        ssize_t n = read(fd, body + total, content_len - total);
        if (n <= 0) {
            free(body);
            return NULL;
        }
        total += (size_t)n;
    }
    body[content_len] = '\0';
    return body;
}

static void resolve_tools_script_path(MonitorServer* ms, const char* script_name,
                                      char* out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (ms && ms->html_path[0]) {
        char dir[512];
        snprintf(dir, sizeof(dir), "%s", ms->html_path);
        char* slash = path_last_sep(dir);
        if (slash) *slash = '\0';
        slash = path_last_sep(dir);
        if (slash) *slash = '\0';
        snprintf(out, out_sz, "%s/%s", dir, script_name);
        return;
    }
    snprintf(out, out_sz, "tools/%s", script_name);
}


/* ── exec 生命周期（R3）：超时整组杀、并发上限、输出上限 ──
 * 此前 read/waitpid 无截止：python 挂死即 handler 线程+fd 永久
 * 占用，重复请求可耗尽；8KB 输出静默截断仍回 200。现口径：
 *   - 并发 MONITOR_EXEC_MAX_CONCURRENT，超限 503 不排队；
 *   - 子进程 setsid 自成进程组，超时/超限 kill(-pid) 整组
 *     SIGKILL（连 python 拉起的子进程一起收），回 504/502；
 *   - 输出动态增长到上限，超限显式 502，不截断冒充完整；
 *   - 子进程非零退出但有输出时仍回 200 带原文（modelctl 以
 *     JSON 报业务错误、退出码非零，前端按 body 判，口径不变）；
 *     无输出回 500 并带退出状态。 */
#ifndef _WIN32
typedef struct {
    char*  buf;
    size_t len;
    bool   timed_out;
    bool   too_large;
    int    status;      /**< waitpid status，-1=未回收到 */
} ExecCollect;

static bool exec_acquire(MonitorServer* ms) {
    int cur = __atomic_add_fetch(&ms->exec_inflight, 1, __ATOMIC_SEQ_CST);
    if (cur > MONITOR_EXEC_MAX_CONCURRENT) {
        __atomic_sub_fetch(&ms->exec_inflight, 1, __ATOMIC_SEQ_CST);
        return false;
    }
    return true;
}

static void exec_release(MonitorServer* ms) {
    __atomic_sub_fetch(&ms->exec_inflight, 1, __ATOMIC_SEQ_CST);
}

static void exec_kill_group(pid_t pid) {
    /* setsid 竞态：组还没建好时 kill(-pid) 失败，退回杀单进程。 */
    if (kill(-pid, SIGKILL) != 0) kill(pid, SIGKILL);
}

/* 读 stdout 到 EOF/超时/超限，并回收子进程。out_fd 归本函数关。 */
static void exec_collect(pid_t pid, int out_fd, double timeout_sec,
                         size_t max_bytes, ExecCollect* res) {
    memset(res, 0, sizeof(*res));
    res->status = -1;
    size_t cap = 8192;
    res->buf = (char*)malloc(cap);
    if (!res->buf) {
        exec_kill_group(pid);
        close(out_fd);
        while (waitpid(pid, &res->status, 0) < 0 && errno == EINTR) {}
        return;
    }
    uint64_t deadline = clock_now_monotonic_wall_us() +
                        (uint64_t)(timeout_sec * 1000000.0);
    bool eof = false, reaped = false;
    while (!eof || !reaped) {
        uint64_t now = clock_now_monotonic_wall_us();
        if (now >= deadline) { res->timed_out = true; break; }
        int slice_ms = (int)((deadline - now) / 1000);
        if (slice_ms > 50) slice_ms = 50;
        if (!eof) {
            struct pollfd pfd = { .fd = out_fd, .events = POLLIN };
            int pr = poll(&pfd, 1, slice_ms);
            if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
                if (res->len + 4096 + 1 > cap) {
                    size_t want = cap * 2;
                    if (want > max_bytes + 4096 + 1)
                        want = max_bytes + 4096 + 1;
                    char* grown = (char*)realloc(res->buf, want);
                    if (!grown) { res->too_large = true; break; }
                    res->buf = grown;
                    cap = want;
                }
                ssize_t n = read(out_fd, res->buf + res->len,
                                 cap - 1 - res->len);
                if (n > 0) {
                    res->len += (size_t)n;
                    if (res->len > max_bytes) {
                        res->too_large = true;
                        break;
                    }
                } else if (n == 0) {
                    eof = true;
                } else if (errno != EINTR && errno != EAGAIN) {
                    eof = true;
                }
            } else if (pr < 0 && errno != EINTR) {
                eof = true;
            }
        } else {
            usleep(10000);
        }
        if (!reaped) {
            pid_t w = waitpid(pid, &res->status, WNOHANG);
            if (w == pid) reaped = true;
            else if (w < 0 && errno == ECHILD) reaped = true;
        }
        /* 子进程已退出且管道已空：poll 会给 HUP，eof 随之置位；
         * 孙进程若持有 stdout 不放，靠 deadline 兜底整组杀。 */
    }
    if (res->timed_out || res->too_large) {
        exec_kill_group(pid);
        if (!reaped) {
            /* SIGKILL 后回收必达；仍给 2s 上界防 D 状态进程
             * 把 handler 再挂死（超时后 status=-1 如实）。 */
            uint64_t reap_deadline = clock_now_monotonic_wall_us() +
                                     2000000ULL;
            while (clock_now_monotonic_wall_us() < reap_deadline) {
                pid_t w = waitpid(pid, &res->status, WNOHANG);
                if (w == pid || (w < 0 && errno == ECHILD)) break;
                usleep(10000);
            }
        }
    }
    close(out_fd);
    res->buf[res->len] = '\0';
}

static void exec_send_result(int fd, MonitorServer* ms, ExecCollect* res,
                             bool keep_alive) {
    char body[256];
    if (res->timed_out) {
        snprintf(body, sizeof(body),
                 "{\"ok\":false,\"error\":\"exec timeout\","
                 "\"timeout_sec\":%.0f}", ms->exec_timeout_sec);
        send_response_ka(fd, "504 Gateway Timeout", "application/json",
                         body, keep_alive);
    } else if (res->too_large) {
        send_response_ka(fd, "502 Bad Gateway", "application/json",
                         "{\"ok\":false,\"error\":\"exec output too large\"}",
                         keep_alive);
    } else if (res->len > 0) {
        send_response_ka(fd, "200 OK", "application/json", res->buf,
                         keep_alive);
    } else {
        snprintf(body, sizeof(body),
                 "{\"ok\":false,\"error\":\"no output\","
                 "\"exit_status\":%d}", res->status);
        send_response_ka(fd, "500 Internal Server Error",
                         "application/json", body, keep_alive);
    }
}
#endif /* !_WIN32 */

static void exec_python_tool(int fd, const char* script_name, const char* cmd,
                             const char* json_body, MonitorServer* ms,
                             bool keep_alive) {
#if defined(_WIN32)
    (void)script_name; (void)cmd; (void)json_body; (void)ms;
    send_response_ka(fd, "501 Not Implemented", "application/json",
                  "{\"ok\":false,\"error\":\"python tool bridge is not available on native Windows\"}", keep_alive);
    if (!keep_alive) close(fd);
#else
    if (!exec_acquire(ms)) {
        send_response_ka(fd, "503 Service Unavailable", "application/json",
                      "{\"ok\":false,\"error\":\"exec busy\"}", keep_alive);
        if (!keep_alive) close(fd);
        return;
    }
    int stdin_pipe[2] = {-1, -1};
    int stdout_pipe[2] = {-1, -1};
    if (pipe(stdin_pipe) == -1 || pipe(stdout_pipe) == -1) {
        if (stdin_pipe[0] >= 0) { close(stdin_pipe[0]); close(stdin_pipe[1]); }
        if (stdout_pipe[0] >= 0) { close(stdout_pipe[0]); close(stdout_pipe[1]); }
        send_response_ka(fd, "500 Internal Server Error", "application/json",
                      "{\"ok\":false,\"error\":\"pipe failed\"}", keep_alive);
        if (!keep_alive) close(fd);
        exec_release(ms);
        return;
    }

    pid_t pid = fork();
    if (pid == -1) {
        close(stdin_pipe[0]);  close(stdin_pipe[1]);
        close(stdout_pipe[0]); close(stdout_pipe[1]);
        send_response_ka(fd, "500 Internal Server Error", "application/json",
                      "{\"ok\":false,\"error\":\"fork failed\"}", keep_alive);
        if (!keep_alive) close(fd);
        exec_release(ms);
        return;
    }

    if (pid == 0) {
        setsid();  /* 自成进程组：超时整组回收，不留孙进程 */
        close(stdin_pipe[1]);
        close(stdout_pipe[0]);
        dup2(stdin_pipe[0], STDIN_FILENO);
        dup2(stdout_pipe[1], STDOUT_FILENO);
        dup2(stdout_pipe[1], STDERR_FILENO);
        close(stdin_pipe[0]);
        close(stdout_pipe[1]);

        char script[768];
        resolve_tools_script_path(ms, script_name, script, sizeof(script));
        const char* argv[] = {"python3", script, cmd, "--json", NULL};
        execvp("python3", (char* const*)argv);
        _exit(1);
    }

    close(stdin_pipe[0]);
    close(stdout_pipe[1]);

    /* body 上限 16KB（调用方 read_post_body 钳制）小于 pipe
     * 容量，子进程不读也不会堵满；仍循环写防 partial/EINTR。 */
    if (json_body) {
        const char* p = json_body;
        size_t left = strlen(json_body);
        while (left > 0) {
            ssize_t w = write(stdin_pipe[1], p, left);
            if (w > 0) { p += w; left -= (size_t)w; }
            else if (w < 0 && errno == EINTR) continue;
            else break;  /* EPIPE：子进程已死，collect 面报无输出 */
        }
    }
    close(stdin_pipe[1]);

    ExecCollect res;
    exec_collect(pid, stdout_pipe[0], ms->exec_timeout_sec,
                 MONITOR_EXEC_MAX_OUTPUT_BYTES, &res);
    exec_send_result(fd, ms, &res, keep_alive);
    free(res.buf);
    if (!keep_alive) close(fd);
    exec_release(ms);
#endif
}

/* ── 执行 modelctl.py 子命令（训练管理的统一入口） ──────────
 *
 * 架构原则: C++ 服务器只做实时数据+静态文件; 训练管理归 modelctl.py CLI。
 * 本函数是两者间的最薄桥接层:
 *   fork → pipe stdin(JSON body) → exec modelctl.py <cmd> --json
 * 不再需要 training_bridge.py 中间层。
 */

static void exec_modelctl(int fd, const char* cmd, const char* json_body,
                          MonitorServer* ms, bool keep_alive) {
    exec_python_tool(fd, "modelctl.py", cmd, json_body, ms, keep_alive);
}

static void exec_opsctl(int fd, const char* cmd, const char* json_body,
                        MonitorServer* ms, bool keep_alive) {
    exec_python_tool(fd, "opsctl.py", cmd, json_body, ms, keep_alive);
}

static void exec_incident_trace(int fd, const char* topology_file,
                                MonitorServer* ms, bool keep_alive) {
#if defined(_WIN32)
    (void)topology_file; (void)ms;
    send_response_ka(fd, "501 Not Implemented", "application/json",
                  "{\"ok\":false,\"error\":\"incident trace is not available on Windows\"}", keep_alive);
    if (!keep_alive) close(fd);
#else
    if (!exec_acquire(ms)) {
        send_response_ka(fd, "503 Service Unavailable", "application/json",
                      "{\"ok\":false,\"error\":\"exec busy\"}", keep_alive);
        if (!keep_alive) close(fd);
        return;
    }
    int stdout_pipe[2] = {-1, -1};
    if (pipe(stdout_pipe) == -1) {
        send_response_ka(fd, "500 Internal Server Error", "application/json",
                      "{\"ok\":false,\"error\":\"pipe failed\"}", keep_alive);
        if (!keep_alive) close(fd);
        exec_release(ms);
        return;
    }

    pid_t pid = fork();
    if (pid == -1) {
        close(stdout_pipe[0]); close(stdout_pipe[1]);
        send_response_ka(fd, "500 Internal Server Error", "application/json",
                      "{\"ok\":false,\"error\":\"fork failed\"}", keep_alive);
        if (!keep_alive) close(fd);
        exec_release(ms);
        return;
    }

    if (pid == 0) {
        setsid();
        close(stdout_pipe[0]);
        dup2(stdout_pipe[1], STDOUT_FILENO);
        close(stdout_pipe[1]);

        char script[768];
        resolve_tools_script_path(ms, "trace_incident.py", script, sizeof(script));
        const char* tf = (topology_file && topology_file[0]) ? topology_file : "/tmp/flow_topology.json";
        const char* argv[] = {"python3", script, "--json", tf, "--export-json", NULL};
        execvp("python3", (char* const*)argv);
        _exit(1);
    }

    close(stdout_pipe[1]);

    ExecCollect res;
    exec_collect(pid, stdout_pipe[0], ms->exec_timeout_sec,
                 MONITOR_INCIDENT_MAX_OUTPUT_BYTES, &res);
    if (res.timed_out || res.too_large || res.len == 0 ||
        res.buf[0] == '{') {
        exec_send_result(fd, ms, &res, keep_alive);
    } else {
        cJSON* wrap = cJSON_CreateObject();
        cJSON_AddBoolToObject(wrap, "ok", false);
        cJSON_AddStringToObject(wrap, "raw_output", res.buf);
        char* wrap_s = cJSON_PrintUnformatted(wrap);
        send_response_ka(fd, "200 OK", "application/json", wrap_s ? wrap_s : "{\"ok\":false}", keep_alive);
        if (wrap_s) free(wrap_s);
        cJSON_Delete(wrap);
    }
    free(res.buf);
    if (!keep_alive) close(fd);
    exec_release(ms);
#endif
}

/* ── 处理单个连接 ────────────────────────────────────────── */


/* ── 请求防线（Host/CORS/CSRF/token，按副作用划界）──────────
 * 默认防线是 bind loopback（monitor_server_create），但浏览器
 * 跨站简单请求打 localhost 不受 CORS 预检拦截，DNS rebinding
 * 更能让恶意域名同源读全部 GET 面。故所有请求先过：
 *   1. Host allowlist：localhost / 127.0.0.0/8 / [::1] / bind
 *      地址本身，陌生 Host（rebinding 形态）一律 403。bind
 *      通配（0.0.0.0/::）时 Host 无从校验、放行，防线改由
 *      下面的 token 门承担，明说不假装。
 *   2. 响应不发 Access-Control-Allow-Origin: *（前端同源
 *      served by flowmond）；POST、exec 类 GET、/api 数据面
 *      带非 loopback Origin 或 Sec-Fetch-Site: cross-site
 *      → 403（堵跨站简单 POST 与 <img> GET 触发 exec）。
 *      loopback Origin 放行意味着本机任意 dev 服务页面能打
 *      控制面——这是 loopback 信任域的明示边界，不是认证；
 *      要隔离本机其它页面就设 token。
 *   3. 副作用面同口径：控制 POST 与 exec 类 GET（training/
 *      ops status、incident trace 都会 fork+exec Python）
 *      设了 FLOWMOND_CONTROL_TOKEN 必须带 X-Flowmond-Token
 *      （常时比较）；bind 非 loopback 且未设 token 一律 403。
 *   4. bind 非 loopback 时 /api 数据面（/api/health/live
 *      除外，供编排探针判活）同样要 token、无 token 403，
 *      只读面不公开。静态前端壳仍可达，数据拿不到。
 *      loopback bind 下只读 GET 不受 token 约束（本地开发
 *      口径），exec/控制面仍受。 */

static bool header_value(const char* req, const char* name,
                         char* out, size_t out_sz) {
    size_t nlen = strlen(name);
    const char* p = req;
    while ((p = strstr(p, "\r\n")) != NULL) {
        p += 2;
        if (p[0] == '\r' || p[0] == '\0') break;  /* 头结束 */
        if (strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char* v = p + nlen + 1;
            while (*v == ' ' || *v == '\t') v++;
            const char* e = strstr(v, "\r\n");
            size_t len = e ? (size_t)(e - v) : strlen(v);
            while (len > 0 && (v[len - 1] == ' ' || v[len - 1] == '\t'))
                len--;  /* 去尾随 OWS */
            if (len >= out_sz) {
                /* 超长不静默截断成另一个值（截断前缀可能恰好
                 * 冒充 loopback Host/Origin）：回空值，调用方
                 * 按不合法处理（Host/Origin/token 均 fail-closed）。 */
                out[0] = '\0';
                return true;
            }
            memcpy(out, v, len);
            out[len] = '\0';
            return true;
        }
    }
    return false;
}

/* 同名头出现次数（只数头区）。重复 Host 按 HTTP 规范拒收：
 * 首胜会让前置代理与本服务对 Host 理解不一致（走私面，R3）。 */
static int header_count(const char* req, const char* name) {
    size_t nlen = strlen(name);
    int count = 0;
    const char* p = req;
    while ((p = strstr(p, "\r\n")) != NULL) {
        p += 2;
        if (p[0] == '\r' || p[0] == '\0') break;
        if (strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') count++;
    }
    return count;
}

/* 头区畸形扫描（R4）：字段名与冒号间空白（"Host : evil"）、
 * obs-fold 折叠行（行首空白）、无冒号行、字段名含非 token
 * 字符、裸 LF/CR——本服务此前整行忽略这类头，前置代理若认
 * 它就是与重复 Host 同族的理解不一致走私面（RFC 7230 要求
 * 400 拒收）。一律在 guard 入口拒，不数一套读一套。 */
static bool headers_malformed(const char* req) {
    const char* p = strstr(req, "\r\n");
    if (!p) return true;  /* 连请求行都无 CRLF */
    /* 请求行同样扫裸 LF/CR 与控制字符（R5：此前只扫头区，
     * "GET /x HTTP/1.1\nX-A: 1\r\n..." 裸 LF 混在请求行里
     * 照常 200，与"裸 LF 一律拒"宣称差一格）。HTAB 在请求行
     * 里也不是合法分隔符，一并拒。 */
    for (const char* q = req; q < p; q++) {
        unsigned char c = (unsigned char)*q;
        if (c < 0x20 || c == 0x7f) return true;
    }
    p += 2;
    while (p[0] != '\r' && p[0] != '\0') {
        if (p[0] == ' ' || p[0] == '\t') return true;  /* obs-fold */
        const char* eol = strstr(p, "\r\n");
        if (!eol) return true;
        /* 裸 LF/CR：行内出现 \n 或 \r 即与 CRLF 分行口径分叉 */
        for (const char* q = p; q < eol; q++)
            if (*q == '\n' || *q == '\r') return true;
        const char* colon = memchr(p, ':', (size_t)(eol - p));
        if (!colon || colon == p) return true;
        /* 头值控制字符拒收（HTAB 除外，obs-text >=0x80 放行）：
         * "Sec-Fetch-Site: cross-site\x0b" 精确匹配落空曾放行，
         * 代理若规范化掉控制字符就是理解分叉（R5）。 */
        for (const char* q = colon + 1; q < eol; q++) {
            unsigned char c = (unsigned char)*q;
            if ((c < 0x20 && c != '\t') || c == 0x7f) return true;
        }
        for (const char* q = p; q < colon; q++) {
            unsigned char c = (unsigned char)*q;
            bool token = (c >= 'a' && c <= 'z') ||
                         (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') ||
                         strchr("!#$%&'*+-.^_`|~", c) != NULL;
            if (!token) return true;  /* 含名后空白 */
        }
        p = eol + 2;
    }
    return false;
}

/* 严格点分四段 IPv4：每段 1-3 位纯数字、值 <=255、无前导
 * 空段。Host 与 Origin 共用同一解析（R3：此前 Origin 只查
 * 127. 前缀后数字点，127.999.999.999 也被判 loopback）。 */
static bool parse_ipv4_strict(const char* s, size_t len, int* first_out) {
    size_t i = 0;
    for (int part = 0; part < 4; part++) {
        if (i >= len || s[i] < '0' || s[i] > '9') return false;
        int val = 0, digits = 0;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            val = val * 10 + (s[i] - '0');
            if (++digits > 3 || val > 255) return false;
            i++;
        }
        if (part == 0 && first_out) *first_out = val;
        if (part < 3) {
            if (i >= len || s[i] != '.') return false;
            i++;
        }
    }
    return i == len;
}

/* 可选 :port 校验：p 指向 ':' 或串尾。port 须 1-5 位数字、
 * 1..65535，其后只许串尾（allow_slash 时许单个 '/' 收尾）。 */
static bool port_suffix_ok(const char* p, bool allow_slash) {
    if (*p == '\0') return true;
    if (allow_slash && strcmp(p, "/") == 0) return true;
    if (*p != ':') return false;
    p++;
    if (!*p) return false;
    long val = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') {
        val = val * 10 + (*p - '0');
        if (++digits > 5 || val > 65535) return false;
        p++;
    }
    if (digits == 0 || val == 0) return false;
    if (*p == '\0') return true;
    return allow_slash && strcmp(p, "/") == 0;
}

/* Origin 是否 loopback 源：http(s)://127.0.0.0/8|localhost|
 * [::1]，可选合法 :port，其后只许串尾或单个 '/'。与 Host
 * 同一严格解析：127.999.999.999、[::1]evil.example、
 * 127.evil.com、带 userinfo/路径的形态一律不算 loopback。 */
static bool origin_is_loopback(const char* origin) {
    const char* host = NULL;
    if (strncmp(origin, "http://", 7) == 0) host = origin + 7;
    else if (strncmp(origin, "https://", 8) == 0) host = origin + 8;
    else return false;
    if (strncmp(host, "[::1]", 5) == 0)
        return port_suffix_ok(host + 5, true);
    if (strncasecmp(host, "localhost", 9) == 0)
        return port_suffix_ok(host + 9, true);
    /* IPv4 主机部分到 ':'/'/'/串尾为止，整体严格点分且首段 127 */
    size_t hlen = strcspn(host, ":/");
    int first = -1;
    return parse_ipv4_strict(host, hlen, &first) && first == 127 &&
           port_suffix_ok(host + hlen, true);
}

static bool const_time_eq(const char* a, const char* b) {
    size_t la = strlen(a), lb = strlen(b);
    unsigned diff = (unsigned)(la ^ lb);
    size_t n = la > lb ? la : lb;
    for (size_t i = 0; i < n; i++) {
        unsigned ca = i < la ? (unsigned char)a[i] : 0;
        unsigned cb = i < lb ? (unsigned char)b[i] : 0;
        diff |= ca ^ cb;
    }
    return diff == 0;
}

/* 敏感路由单源表（R4）：控制 POST 与 exec GET 的分类只在
 * 这一张表定义，is_control_post/is_exec_get 都从它派生；
 * dispatch 的 strcmp 分支与本表由
 * test_monitor_http_integrity 的对账断言守（POST 分支除只读
 * map 只读三条外必须恰等于控制集；副作用判定是全文件传递
 * 污染分析——危险原语 fork/exec-family/system/popen/kill/写文件/
 * 未登记外部调用先污染其所在函数，再沿调用链污染 helper，
 * 分支调到任一污染函数即算副作用分支，POST 副作用集须恰
 * 等于控制集、GET 副作用集须恰等于 exec 集），新增副作用
 * 路由哪怕经不以 exec_ 命名的 helper 间接触发、漏登记名单
 * 也会让测试红，不再静默降级为只读面（R2 GET exec 裸奔、
 * R6 架构席 helper 形态绕过正是此形态）。 */
typedef enum { ROUTE_CONTROL_POST, ROUTE_EXEC_GET } SensitiveRouteKind;
static const struct {
    const char* method;
    const char* path;
    SensitiveRouteKind kind;
} kSensitiveRoutes[] = {
    {"POST", "/api/sim/run", ROUTE_CONTROL_POST},
    {"POST", "/api/game/control", ROUTE_CONTROL_POST},
    {"POST", "/api/game/rescue", ROUTE_CONTROL_POST},
    {"POST", "/api/environment", ROUTE_CONTROL_POST},
    {"POST", "/api/training/start", ROUTE_CONTROL_POST},
    {"POST", "/api/training/promote", ROUTE_CONTROL_POST},
    {"POST", "/api/ops/run", ROUTE_CONTROL_POST},
    {"POST", "/api/vis/health", ROUTE_CONTROL_POST},
    {"GET", "/api/training/status", ROUTE_EXEC_GET},
    {"GET", "/api/ops/status", ROUTE_EXEC_GET},
    {"GET", "/api/incident/trace", ROUTE_EXEC_GET},
};

static bool is_control_post(const char* path) {
    for (size_t i = 0; i < sizeof(kSensitiveRoutes) /
                                sizeof(kSensitiveRoutes[0]); i++)
        if (kSensitiveRoutes[i].kind == ROUTE_CONTROL_POST &&
            strcmp(path, kSensitiveRoutes[i].path) == 0) return true;
    return false;
}

static bool guard_403(int fd, const char* error) {
    char body[192];
    snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", error);
    send_response(fd, "403 Forbidden", "application/json", body);
    close(fd);
    return false;
}

/* Host 是否在 allowlist：localhost / 127.0.0.0/8 / [::1] /
 * bind 地址本身（可带合法 :port）。通配 bind 放行（见上注释）。
 * port 须纯数字 1..65535，[::1] 后只许 :port 或串尾——
 * [::1]evil、localhost:abc 这类形态不放行。 */
static bool host_is_allowed(MonitorServer* ms, const char* host_hdr) {
    if (!host_hdr || !host_hdr[0]) return false;
    if (strcmp(ms->bind_addr, "0.0.0.0") == 0 ||
        strcmp(ms->bind_addr, "::") == 0) return true;
    char host[256];
    snprintf(host, sizeof(host), "%s", host_hdr);
    if (host[0] == '[') {
        char* close_b = strchr(host, ']');
        if (!close_b) return false;
        if (!port_suffix_ok(close_b + 1, false)) return false;
        close_b[1] = '\0';
        return strcmp(host, "[::1]") == 0;
    }
    /* 去掉 :port：只许单个冒号且 port 合法；多冒号只认裸 ::1 */
    char* colon = strchr(host, ':');
    if (colon) {
        if (strchr(colon + 1, ':') != NULL)
            return strcmp(host, "::1") == 0;
        if (!port_suffix_ok(colon, false)) return false;
        *colon = '\0';
    }
    size_t hlen = strlen(host);
    if (hlen > 1 && host[hlen - 1] == '.' &&
        strncasecmp(host, "localhost", 9) == 0)
        host[hlen - 1] = '\0';  /* localhost. 根点形态 */
    if (strcasecmp(host, "localhost") == 0) return true;
    if (strcmp(host, "::1") == 0) return true;
    if (strcasecmp(host, ms->bind_addr) == 0) return true;
    int first = -1;
    return parse_ipv4_strict(host, strlen(host), &first) && first == 127;
}

/* exec 类 GET：无 body 但会 fork+exec Python，有副作用与
 * 资源消耗，按控制面口径管，不按只读 GET 放行。 */
static bool is_exec_get(const char* path) {
    for (size_t i = 0; i < sizeof(kSensitiveRoutes) /
                                sizeof(kSensitiveRoutes[0]); i++)
        if (kSensitiveRoutes[i].kind == ROUTE_EXEC_GET &&
            strcmp(path, kSensitiveRoutes[i].path) == 0) return true;
    return false;
}

static bool token_ok(MonitorServer* ms, const char* req) {
    char tok[160];
    return header_value(req, "X-Flowmond-Token", tok, sizeof(tok)) &&
           const_time_eq(tok, ms->control_token);
}

/* @return true 允许；false 已回 403 并关连接，调用方直接 return false */
static bool request_guard(int fd, MonitorServer* ms, const char* req,
                          const char* method, const char* path) {
    char host[256];
    if (headers_malformed(req)) {
        return guard_403(fd, "malformed header");
    }
    if (header_count(req, "Host") != 1 ||
        !header_value(req, "Host", host, sizeof(host)) ||
        !host_is_allowed(ms, host)) {
        return guard_403(fd, "host not allowed");
    }
    if (header_count(req, "Origin") > 1) {
        return guard_403(fd, "duplicate origin");
    }
    /* 重复 token/Sec-Fetch-Site 同拒（R4）：首胜读取与代理/
     * 浏览器口径分叉面与重复 Host 同族，不留例外。R7 补齐
     * Connection/Accept-Encoding/Expect：此前三者首胜，
     * "Connection: keep-alive" + "Connection: close" 第二个
     * close 被忽略，与重复 Host/CL 的口径不一致。 */
    if (header_count(req, "X-Flowmond-Token") > 1 ||
        header_count(req, "Sec-Fetch-Site") > 1 ||
        header_count(req, "Connection") > 1 ||
        header_count(req, "Accept-Encoding") > 1 ||
        header_count(req, "Expect") > 1) {
        return guard_403(fd, "duplicate header");
    }
    /* 重复 Content-Length 首胜、TE+CL 共存是请求走私最经典
     * 形态（R5：双 CL 此前回 200 执行）。本服务不支持
     * chunked，Transfer-Encoding 出现即拒，不做半套解析。 */
    if (header_count(req, "Content-Length") > 1 ||
        header_count(req, "Transfer-Encoding") > 0) {
        return guard_403(fd, "duplicate content-length");
    }
    bool is_post = strcmp(method, "POST") == 0;
    bool is_get = strcmp(method, "GET") == 0;
    bool control = is_post && is_control_post(path);
    bool exec_get = is_get && is_exec_get(path);
    bool api = strncmp(path, "/api/", 5) == 0;
    bool live_probe = strcmp(path, "/api/health/live") == 0;

    if (is_post || exec_get || (is_get && api)) {
        char origin[256];
        if (header_value(req, "Origin", origin, sizeof(origin)) &&
            !origin_is_loopback(origin)) {
            return guard_403(fd, "cross-origin request refused");
        }
        char fetch_site[64];
        if (header_value(req, "Sec-Fetch-Site", fetch_site,
                         sizeof(fetch_site)) &&
            strcasecmp(fetch_site, "cross-site") == 0) {
            return guard_403(fd, "cross-site request refused");
        }
    }
    bool sensitive = control || exec_get ||
                     (!ms->bind_is_loopback && api && !live_probe);
    if (!sensitive) return true;
    if (ms->control_token_invalid) {
        return guard_403(fd, "FLOWMOND_CONTROL_TOKEN invalid (too long)");
    }
    if (ms->control_token[0]) {
        if (!token_ok(ms, req))
            return guard_403(fd, "control token required");
        return true;
    }
    if (!ms->bind_is_loopback) {
        return guard_403(fd, "FLOWMOND_CONTROL_TOKEN required on "
                             "non-loopback bind");
    }
    return true;
}


#ifndef _WIN32
/* ── sim/run demo 生命周期（R6 实例化）────────────────────
 * demo 由 sim/run fork+setsid 自成进程组，pid 记在所属
 * MonitorServer 实例上（此前进程全局单槽：多实例停一个
 * 回收另一个的 demo、第二个实例 sim/run 误 409）。
 * 回收时先在锁内摘下 pid 再锁外等待（此前持锁等最长
 * 1s+SIGKILL，期间 sim/run 全堵在锁上）；组长已被别处
 * 回收（ECHILD）时仍对进程组发信号——组长退出不等于
 * 组内子进程退出，只 waitpid 会漏杀整组。pid 复用风险
 * 由「摘 pid 后立即信号、组长未回收前 pid 不复用」收窄，
 * ECHILD 形态下组长已回收、pgid 理论可复用，窗口为
 * 本实例 demo 刚退出到停服之间，明说取舍：漏杀长驻
 * demo 的代价大于该窄窗误信号。 */
static bool route_demo_group_alive(pid_t demo) {
    return demo > 0 && (kill(-demo, 0) == 0 || errno == EPERM);
}

static void route_demo_signal(pid_t demo, int sig, bool leader_done) {
    if (kill(-demo, sig) != 0 && !leader_done)
        kill(demo, sig);  /* setsid 竞态：组未建好时杀单进程 */
}

/* 停服回收本实例 demo：SIGTERM 整组、1s 不退 SIGKILL，
 * 组长 waitpid 回收、组内残留以 kill(-pid,0) 探活确认。 */
static void route_demo_stop(MonitorServer* ms) {
    pthread_mutex_lock(&ms->route_demo_mutex);
    pid_t demo = ms->route_demo_pid;
    ms->route_demo_pid = 0;
    pthread_mutex_unlock(&ms->route_demo_mutex);
    if (demo <= 0) return;
    bool leader_done = false;
    pid_t w = waitpid(demo, NULL, WNOHANG);
    if (w == demo || (w < 0 && errno == ECHILD)) leader_done = true;
    if (leader_done && !route_demo_group_alive(demo)) return;
    route_demo_signal(demo, SIGTERM, leader_done);
    for (int i = 0; i < 100; i++) {
        if (!leader_done) {
            w = waitpid(demo, NULL, WNOHANG);
            if (w == demo || (w < 0 && errno == ECHILD))
                leader_done = true;
        }
        if (leader_done && !route_demo_group_alive(demo)) return;
        usleep(10000);
    }
    route_demo_signal(demo, SIGKILL, leader_done);
    if (!leader_done) {
        while (waitpid(demo, NULL, 0) < 0 && errno == EINTR) {}
    }
    for (int i = 0; i < 100 && route_demo_group_alive(demo); i++)
        usleep(10000);
}
#endif /* !_WIN32 */

/* dispatch_request: 处理单个 HTTP 请求。
 * 返回 true 表示连接可继续（keep-alive），false 表示已关闭。
 * client_keep_alive 是 handle_client 算好的有效值（客户端
 * 意愿 && 分帧已知）：POST/静态/JSON 在其为 true 时复用
 * 连接，pipelined 下一请求由连接缓冲 carryover 喂入（R6）；
 * guard 403 / 畸形 / SSE 仍关连接。
 * - 静态资源用 send_response_full（keep-alive + 路径分级缓存 + gzip）。
 * - SSE 路径绝对不走 gzip —— 压缩会缓冲实时数据，重现 "Waiting for data"。 */
/* finish_response: 根据 client_keep_alive 决定是否保持连接。
 * client_keep_alive 为 false 时显式 close(fd)，杜绝文件描述符泄漏与 CLOSE-WAIT 堆积；
 * client_keep_alive 为 true 时保持连接给 handle_client 的 keep-alive 循环复用。 */
static inline bool finish_response(int fd, bool client_keep_alive) {
    if (!client_keep_alive) {
        close(fd);
        return false;
    }
    return true;
}

static bool dispatch_request(int fd, MonitorServer* ms,
                              char* req, ssize_t req_len,
                              const char* accept_encoding,
                              bool client_keep_alive) {
    (void)req_len;  /* req 已 NUL 结尾，长度按 strlen 算；参数保留为后续扩展 */
    /* Parse the HTTP request line (first line) into method + path so routing
     * matches on the real request target rather than a substring that could
     * appear anywhere in the headers/body (e.g. a Referer header). */
    char method[8] = {0};
    char path[512] = {0};
    {
        const char* sp1 = strchr(req, ' ');
        if (sp1) {
            size_t mlen = (size_t)(sp1 - req);
            if (mlen >= sizeof(method)) mlen = sizeof(method) - 1;
            memcpy(method, req, mlen);
            method[mlen] = '\0';
            const char* pstart = sp1 + 1;
            const char* sp2 = strpbrk(pstart, " \r\n");
            size_t plen = sp2 ? (size_t)(sp2 - pstart) : strlen(pstart);
            if (plen >= sizeof(path)) plen = sizeof(path) - 1;
            memcpy(path, pstart, plen);
            path[plen] = '\0';
        }
    }
    /* Strip an optional query string so exact path matching still works.
     * query 指针保留（qs+1 仍是原查询串），/api/world/layout 按
     * hash= 校验文件指纹用。 */
    char* qs = strchr(path, '?');
    const char* query = qs ? qs + 1 : "";
    if (qs) *qs = '\0';

    /* Malformed request line (no method/path) → 400 Bad Request. */
    if (method[0] == '\0' || path[0] == '\0') {
        send_response(fd, "400 Bad Request", "text/plain", "bad request");
        close(fd);
        return false;
    }

    if (!request_guard(fd, ms, req, method, path)) return false;

    /* CORS preflight：只给 loopback 源回 ACAO（本地 dev 前端），
     * 其它源不回，浏览器自然拦下跨源读/写。 */
    if (strcmp(method, "OPTIONS") == 0) {
        char origin[256];
        char cors[640];
        int cl;
        if (header_value(req, "Origin", origin, sizeof(origin)) &&
            origin_is_loopback(origin)) {
            cl = snprintf(cors, sizeof(cors),
                "HTTP/1.1 204\r\nAccess-Control-Allow-Origin: %s\r\n"
                "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                "Access-Control-Allow-Headers: Content-Type, X-Flowmond-Token\r\n"
                "Vary: Origin\r\n\r\n", origin);
        } else {
            cl = snprintf(cors, sizeof(cors), "HTTP/1.1 204\r\n\r\n");
        }
        if (cl > 0) safe_write(fd, cors, (size_t)cl);
        close(fd);
        return false;
    }

    /* Support GET and POST; reject everything else */
    if (strcmp(method, "GET") != 0 && strcmp(method, "POST") != 0) {
        send_response(fd, "405 Method Not Allowed", "text/plain", "method not allowed");
        close(fd);
        return false;
    }

    if (strcmp(method, "POST") == 0) {
        /* POST /api/map/routes -> serve only routes metadata (fast, lightweight ~2KB)
         * Avoids sending the entire 35MB map.json just to populate the route dropdown. */
        if (strcmp(path, "/api/map/routes") == 0) {
            char* body = read_post_body(fd, req, req_len, 1024);
            cJSON* root = body ? cJSON_Parse(body) : NULL;
            cJSON* map = root ? cJSON_GetObjectItemCaseSensitive(root, "map") : NULL;
            const char* map_id = cJSON_IsString(map) ? map->valuestring : NULL;
            bool valid_id = map_id && strlen(map_id) > 0 && strlen(map_id) < 64;
            if (valid_id) {
                for (const char* p = map_id; *p; p++) {
                    char c = *p;
                    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '_' || c == '-')) {
                        valid_id = false;
                        break;
                    }
                }
            }
            if (!valid_id) {
                send_response_ka(fd, "400 Bad Request", "application/json",
                              "{\"ok\":false,\"error\":\"invalid map id\"}", client_keep_alive);
            } else {
                size_t routes_len = 0;
                char routes_path[PATH_MAX];
                snprintf(routes_path, sizeof(routes_path), "maps/%s/routes.json", map_id);
                char* routes_json = read_file(routes_path, &routes_len);
                if (!routes_json) {
                    send_response_ka(fd, "404 Not Found", "application/json",
                                  "{\"ok\":false,\"error\":\"routes not found\"}", client_keep_alive);
                } else {
                    size_t total = routes_len + 32;
                    char* response = (char*)malloc(total);
                    if (!response) {
                        free(routes_json);
                        send_response_ka(fd, "500 Internal Server Error", "application/json",
                                      "{\"ok\":false,\"error\":\"out of memory\"}", client_keep_alive);
                    } else {
                        snprintf(response, total, "{\"ok\":true,\"routes\":%s}", routes_json);
                        send_response_full(fd, "200 OK", "application/json", response,
                                           client_keep_alive, "no-cache", true, accept_encoding);
                        free(response);
                        free(routes_json);
                    }
                }
            }
            cJSON_Delete(root);
            free(body);
            return finish_response(fd, client_keep_alive);
        }

        /* POST /api/map/preview -> serve the authoritative map and routes
         * to the official FlowBoard preview without duplicating geometry.
         * 动态检查 maps/<map_id>/map.json 是否存在，不再硬编码 allowlist。 */
        if (strcmp(path, "/api/map/preview") == 0) {
            char* body = read_post_body(fd, req, req_len, 1024);
            cJSON* root = body ? cJSON_Parse(body) : NULL;
            cJSON* map = root ? cJSON_GetObjectItemCaseSensitive(root, "map") : NULL;
            const char* map_id = cJSON_IsString(map) ? map->valuestring : NULL;
            /* 安全校验：map_id 只允许字母、数字、下划线、连字符 */
            bool valid_id = map_id && strlen(map_id) > 0 && strlen(map_id) < 64;
            if (valid_id) {
                for (const char* p = map_id; *p; p++) {
                    char c = *p;
                    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '_' || c == '-')) {
                        valid_id = false;
                        break;
                    }
                }
            }
            if (!valid_id) {
                send_response_ka(fd, "400 Bad Request", "application/json",
                              "{\"ok\":false,\"error\":\"invalid map id\"}", client_keep_alive);
            } else {
                size_t map_len = 0, routes_len = 0;
                char map_path[PATH_MAX];
                char routes_path[PATH_MAX];

                snprintf(map_path, sizeof(map_path), "maps/%s/map.json", map_id);
                char* map_json = read_file(map_path, &map_len);
                snprintf(routes_path, sizeof(routes_path), "maps/%s/routes.json", map_id);
                char* routes_json = read_file(routes_path, &routes_len);

                /* 若当前工作目录找不到，尝试从 ms->html_path 向上推导到仓库根目录查找 */
                if (!map_json && ms->html_path[0]) {
                    char repo_root[512];
                    snprintf(repo_root, sizeof(repo_root), "%s", ms->html_path);
                    char* s = path_last_sep(repo_root); /* strip index.html */
                    if (s) *s = '\0';
                    s = path_last_sep(repo_root);       /* strip flowboard */
                    if (s) *s = '\0';
                    s = path_last_sep(repo_root);       /* strip tools */
                    if (s) *s = '\0';
                    if (repo_root[0]) {
                        snprintf(map_path, sizeof(map_path), "%s/maps/%s/map.json", repo_root, map_id);
                        map_json = read_file(map_path, &map_len);
                        snprintf(routes_path, sizeof(routes_path), "%s/maps/%s/routes.json", repo_root, map_id);
                        routes_json = read_file(routes_path, &routes_len);
                    }
                }

                /* 若 maps/<map_id>/map.json 仍不存在，尝试查找 scenarios/<map_id>.json 智能合成 */
                if (!map_json) {
                    char sc_path[PATH_MAX];
                    size_t sc_len = 0;
                    snprintf(sc_path, sizeof(sc_path), "scenarios/%s.json", map_id);
                    char* sc_json = read_file(sc_path, &sc_len);
                    if (!sc_json && ms->html_path[0]) {
                        char repo_root[512];
                        snprintf(repo_root, sizeof(repo_root), "%s", ms->html_path);
                        char* s = path_last_sep(repo_root);
                        if (s) *s = '\0';
                        s = path_last_sep(repo_root);
                        if (s) *s = '\0';
                        s = path_last_sep(repo_root);
                        if (s) *s = '\0';
                        if (repo_root[0]) {
                            snprintf(sc_path, sizeof(sc_path), "%s/scenarios/%s.json", repo_root, map_id);
                            sc_json = read_file(sc_path, &sc_len);
                        }
                    }
                    if (sc_json) {
                        cJSON* sc_root = cJSON_Parse(sc_json);
                        cJSON* rn = sc_root ? cJSON_GetObjectItemCaseSensitive(sc_root, "road_network") : NULL;
                        if (rn) {
                            cJSON* edges = cJSON_GetObjectItemCaseSensitive(rn, "edges");
                            cJSON* map_obj = cJSON_CreateObject();
                            cJSON_AddNumberToObject(map_obj, "schema_version", 1);
                            cJSON_AddStringToObject(map_obj, "map_id", map_id);
                            cJSON_AddItemToObject(map_obj, "road_network", cJSON_Duplicate(rn, 1));
                            if (edges) {
                                cJSON_AddItemToObject(map_obj, "roads", cJSON_Duplicate(edges, 1));
                            } else {
                                cJSON_AddItemToObject(map_obj, "roads", cJSON_CreateArray());
                            }
                            {
                                cJSON* jwg = cJSON_GetObjectItemCaseSensitive(sc_root, "world_gen");
                                cJSON* js = cJSON_GetObjectItemCaseSensitive(sc_root, "random_seed");
                                if (jwg) cJSON_AddItemToObject(map_obj, "world_gen", cJSON_Duplicate(jwg, 1));
                                if (js && cJSON_IsNumber(js)) cJSON_AddNumberToObject(map_obj, "random_seed", js->valuedouble);
                            }
                            map_json = cJSON_PrintUnformatted(map_obj);
                            if (map_json) {
                                map_len = strlen(map_json);
                            }
                            cJSON_Delete(map_obj);
                        }
                        if (sc_root) cJSON_Delete(sc_root);
                        free(sc_json);
                    }
                }

                if (!map_json) {
                    free(routes_json);
                    send_response_ka(fd, "404 Not Found", "application/json",
                                  "{\"ok\":false,\"error\":\"map not found\"}", client_keep_alive);
                } else {
                    const char* routes_payload = routes_json ? routes_json : "{\"routes\":[]}";
                    size_t actual_routes_len = routes_json ? routes_len : strlen(routes_payload);
                    size_t total = map_len + actual_routes_len + 32;
                    char* response = (char*)malloc(total);
                    if (!response) {
                        free(map_json);
                        free(routes_json);
                        send_response_ka(fd, "500 Internal Server Error", "application/json",
                                      "{\"ok\":false,\"error\":\"out of memory\"}", client_keep_alive);
                    } else {
                        snprintf(response, total, "{\"ok\":true,\"map\":%s,\"routes\":%s}",
                                 map_json, routes_payload);
                        send_response_full(fd, "200 OK", "application/json", response,
                                           client_keep_alive, "no-cache", true, accept_encoding);
                        free(response);
                        free(map_json);
                        free(routes_json);
                    }
                }
            }
            cJSON_Delete(root);
            free(body);
            return finish_response(fd, client_keep_alive);
        }

        /* POST /api/map/segment -> serve one corridor segment slice（阶段4 按需加载）。
         * body: {"map":"<id>", "segment":N}
         * 读 maps/<id>/segments/map_seg_<N>.json；不存在回退 404（前端走全走廊兜底）。 */
        if (strcmp(path, "/api/map/segment") == 0) {
            char* body = read_post_body(fd, req, req_len, 1024);
            cJSON* root = body ? cJSON_Parse(body) : NULL;
            cJSON* jmap = root ? cJSON_GetObjectItemCaseSensitive(root, "map") : NULL;
            cJSON* jseg = root ? cJSON_GetObjectItemCaseSensitive(root, "segment") : NULL;
            const char* map_id = cJSON_IsString(jmap) ? jmap->valuestring : NULL;
            bool valid_id = map_id && strlen(map_id) > 0 && strlen(map_id) < 64;
            if (valid_id) {
                for (const char* p = map_id; *p; p++) {
                    char cc = *p;
                    if (!((cc >= 'a' && cc <= 'z') || (cc >= 'A' && cc <= 'Z') ||
                          (cc >= '0' && cc <= '9') || cc == '_' || cc == '-')) {
                        valid_id = false;
                        break;
                    }
                }
            }
            long seg_idx = cJSON_IsNumber(jseg) ? (long)jseg->valuedouble : -1;
            if (!valid_id || seg_idx < 0) {
                send_response_ka(fd, "400 Bad Request", "application/json",
                              "{\"ok\":false,\"error\":\"invalid map/segment\"}", client_keep_alive);
            } else {
                char seg_path[PATH_MAX];
                /* segment=-1 特例：返回 segments/index.json（段清单） */
                if (seg_idx == -1)
                    snprintf(seg_path, sizeof(seg_path), "maps/%s/segments/index.json", map_id);
                else
                    snprintf(seg_path, sizeof(seg_path), "maps/%s/segments/map_seg_%ld.json",
                             map_id, seg_idx);
                size_t seg_len = 0;
                char* seg_json = read_file(seg_path, &seg_len);
                if (!seg_json) {
                    send_response_ka(fd, "404 Not Found", "application/json",
                                  "{\"ok\":false,\"error\":\"segment not found\"}", client_keep_alive);
                } else {
                    size_t total = seg_len + 24;
                    char* response = (char*)malloc(total);
                    if (!response) {
                        free(seg_json);
                        send_response_ka(fd, "500 Internal Server Error", "application/json",
                                      "{\"ok\":false,\"error\":\"out of memory\"}", client_keep_alive);
                    } else {
                        int n = snprintf(response, total, "{\"ok\":true,\"map\":%s}", seg_json);
                        send_response_full(fd, "200 OK", "application/json", response,
                                           client_keep_alive, "no-cache", true, accept_encoding);
                        free(response);
                        free(seg_json);
                        (void)n;
                    }
                }
            }
            cJSON_Delete(root);
            free(body);
            return finish_response(fd, client_keep_alive);
        }
#if !defined(_WIN32)
        /* POST /api/sim/run → start one allowlisted map route from FlowBoard.
         * POSIX-only：fork/execl/waitpid 在原生 Windows(mingw) 不存在，
         * 与 exec_python_tool 一致，Windows 跨编译下此路由不注册（门禁收敛）。 */
        if (strcmp(path, "/api/sim/run") == 0) {
            char* body = read_post_body(fd, req, req_len, 1024);
            cJSON* root = body ? cJSON_Parse(body) : NULL;
            cJSON* route = root ? cJSON_GetObjectItemCaseSensitive(root, "route") : NULL;
            const char* route_id = cJSON_IsString(route) ? route->valuestring : NULL;
            cJSON* jmap = root ? cJSON_GetObjectItemCaseSensitive(root, "map") : NULL;
            const char* map_id_run = cJSON_IsString(jmap) ? jmap->valuestring : "city_ring";
            bool allowed = route_id &&
                (strcmp(route_id, "main") == 0 ||
                 strcmp(route_id, "on_ramp") == 0 ||
                 strcmp(route_id, "off_ramp") == 0 ||
                 strcmp(route_id, "viaduct") == 0);
            if (!allowed) {
                send_response_ka(fd, "400 Bad Request", "application/json",
                              "{\"ok\":false,\"error\":\"route is not allowlisted or validated\"}", client_keep_alive);
            } else {
                /* 实例单槽 + 停服守卫同锁判定（R6）：stop 已
                 * 置 running=false 后，卡在 body 读取的 handler
                 * 不许再 fork 出停服回收看不见的 demo（此前
                 * stop 等 client 2s < socket 超时 5s，回收
                 * 检查后 fork 即成孤儿）。fork 在锁内完成，
                 * route_demo_stop 摘 pid 时必然看见它。 */
                pthread_mutex_lock(&ms->route_demo_mutex);
                if (ms->route_demo_pid > 0) {
                    pid_t old = ms->route_demo_pid;
                    pid_t w = waitpid(old, NULL, WNOHANG);
                    if ((w == old || (w < 0 && errno == ECHILD)) &&
                        !route_demo_group_alive(old))
                        ms->route_demo_pid = 0;
                    /* 组长已退但组内子进程仍活：仍算运行中
                     * 409，不许新 demo 与残组并存。 */
                }
                if (!ms->running) {
                    pthread_mutex_unlock(&ms->route_demo_mutex);
                    send_response_ka(fd, "503 Service Unavailable",
                                  "application/json",
                                  "{\"ok\":false,\"error\":\"server is stopping\"}",
                                  client_keep_alive);
                } else if (ms->route_demo_pid > 0) {
                    pthread_mutex_unlock(&ms->route_demo_mutex);
                    send_response_ka(fd, "409 Conflict", "application/json",
                                  "{\"ok\":false,\"error\":\"a route demo is already running\"}", client_keep_alive);
                } else {
                    pid_t pid = fork();
                    if (pid == 0) {
                        /* 长驻 demo 自成进程组（R4）：与 exec 类
                         * 路由同口径整组可回收，不挂在 flowmond
                         * 进程组里被终端信号误伤/漏杀。本实例
                         * 单槽 409 守卫 + 下次请求 WNOHANG 回收
                         * + 停服 route_demo_stop 整组回收（R6
                         * 实例化），僵尸至多一个且有界。 */
                        if (setsid() < 0) _exit(127);
                        char scenario_path[256];
                        if (strcmp(map_id_run, "osm_munich") == 0) {
                            snprintf(scenario_path, sizeof(scenario_path), "scenarios/osm_munich.json");
                        } else if (strcmp(map_id_run, "city_grid") == 0) {
                            snprintf(scenario_path, sizeof(scenario_path), "scenarios/city_grid_map.json");
                        } else if (strcmp(map_id_run, "osm_lujiazui_v2") == 0) {
                            snprintf(scenario_path, sizeof(scenario_path), "scenarios/osm_lujiazui_v2.json");
                        } else {
                            snprintf(scenario_path, sizeof(scenario_path), "scenarios/city_ring_map.json");
                        }
                        execl("/bin/bash", "bash", "scripts/demo.sh", "0",
                              "--scenario", scenario_path,
                              "--route", route_id, "--no-browser", "--skip-services", (char*)NULL);
                        _exit(127);
                    }
                    if (pid > 0) {
                        ms->route_demo_pid = pid;
                        pthread_mutex_unlock(&ms->route_demo_mutex);
                        char response[128];
                        snprintf(response, sizeof(response),
                                 "{\"ok\":true,\"pid\":%ld,\"route\":\"%s\"}",
                                 (long)pid, route_id);
                        send_response_ka(fd, "200 OK", "application/json", response, client_keep_alive);
                    } else {
                        pthread_mutex_unlock(&ms->route_demo_mutex);
                        send_response_ka(fd, "500 Internal Server Error", "application/json",
                                      "{\"ok\":false,\"error\":\"failed to start demo\"}", client_keep_alive);
                    }
                }
            }
            cJSON_Delete(root);
            free(body);
            return finish_response(fd, client_keep_alive);
        }
#endif /* !_WIN32 (POST /api/sim/run is POSIX-only) */
        /* POST /api/game/control → 3D 游戏模式操控注入。
         * enabled=true 原子写控制帧并创建接管标志；enabled=false 删除标志，
         * flowsim 随即恢复 control_node 驱动。 */
        if (strcmp(path, "/api/game/control") == 0) {
            char mode_path[512];
            char input_path[512];
            if (flow_temp_path(mode_path, sizeof(mode_path), "game_mode") != 0 ||
                flow_temp_path(input_path, sizeof(input_path), "game_input.json") != 0) {
                send_response_ka(fd, "500 Internal Server Error", "application/json",
                              "{\"ok\":false,\"error\":\"runtime path failed\"}", client_keep_alive);
                return finish_response(fd, client_keep_alive);
            }
            char* body = read_post_body(fd, req, req_len, 1024);
            cJSON* root = body ? cJSON_Parse(body) : NULL;
            cJSON* enabled = root
                ? cJSON_GetObjectItemCaseSensitive(root, "enabled") : NULL;
            bool valid_enabled = cJSON_IsBool(enabled);
            if (valid_enabled && !cJSON_IsTrue(enabled)) {
                bool mode_removed = unlink(mode_path) == 0 || errno == ENOENT;
                unlink(input_path);
                if (mode_removed) {
                    send_response_ka(fd, "200 OK", "application/json",
                                  "{\"ok\":true,\"enabled\":false}", client_keep_alive);
                } else {
                    send_response_ka(fd, "500 Internal Server Error",
                                  "application/json",
                                  "{\"ok\":false,\"error\":\"release failed\"}", client_keep_alive);
                }
            } else if (valid_enabled) {
                cJSON* throttle = cJSON_GetObjectItemCaseSensitive(root, "throttle");
                cJSON* brake = cJSON_GetObjectItemCaseSensitive(root, "brake");
                cJSON* steer = cJSON_GetObjectItemCaseSensitive(root, "steer");
                cJSON* turn_signal = cJSON_GetObjectItemCaseSensitive(root, "turn_signal");
                cJSON* hazard = cJSON_GetObjectItemCaseSensitive(root, "hazard");
                cJSON* low_beam = cJSON_GetObjectItemCaseSensitive(root, "low_beam");
                bool valid_control = cJSON_IsNumber(throttle) &&
                    throttle->valuedouble >= -1.0 && throttle->valuedouble <= 1.0 &&
                    cJSON_IsNumber(brake) &&
                    brake->valuedouble >= 0.0 && brake->valuedouble <= 1.0 &&
                    cJSON_IsNumber(steer) &&
                    steer->valuedouble >= -0.6 && steer->valuedouble <= 0.6 &&
                    (!turn_signal || (cJSON_IsNumber(turn_signal) &&
                                      (turn_signal->valuedouble == 0.0 ||
                                       turn_signal->valuedouble == 1.0 ||
                                       turn_signal->valuedouble == 2.0))) &&
                    (!hazard || cJSON_IsBool(hazard)) &&
                    (!low_beam || cJSON_IsBool(low_beam));
                if (!valid_control) {
                    send_response_ka(fd, "400 Bad Request", "application/json",
                                  "{\"ok\":false,\"error\":\"invalid control\"}", client_keep_alive);
                } else {
                    cJSON* normalized = cJSON_CreateObject();
                    cJSON_AddNumberToObject(normalized, "throttle", throttle->valuedouble);
                    cJSON_AddNumberToObject(normalized, "brake", brake->valuedouble);
                    cJSON_AddNumberToObject(normalized, "steer", steer->valuedouble);
                    cJSON_AddNumberToObject(normalized, "turn_signal",
                                            turn_signal ? turn_signal->valuedouble : 0.0);
                    cJSON_AddBoolToObject(normalized, "hazard",
                                          hazard && cJSON_IsTrue(hazard));
                    cJSON_AddBoolToObject(normalized, "low_beam",
                                          low_beam && cJSON_IsTrue(low_beam));
                    cJSON_AddNumberToObject(normalized, "wall_us",
                                            (double)clock_now_monotonic_wall_us());
                    char* json = cJSON_PrintUnformatted(normalized);
                    char tmp_path[576];
                    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", input_path);
                    int tmp_fd = json ? mkstemp(tmp_path) : -1;
                    FILE* f = tmp_fd >= 0 ? fdopen(tmp_fd, "w") : NULL;
                    bool written = f && fputs(json, f) != EOF && fflush(f) == 0;
                    if (f && fclose(f) != 0) written = false;
                    if (tmp_fd >= 0 && !f) close(tmp_fd);
                    bool installed = written &&
                        rename(tmp_path, input_path) == 0;
                    FILE* mode = installed ? fopen(mode_path, "w") : NULL;
                    bool mode_written = mode && fputs("browser\n", mode) != EOF;
                    if (mode && fclose(mode) != 0) mode_written = false;
                    if (installed && mode_written) {
                        send_response_ka(fd, "200 OK", "application/json",
                                      "{\"ok\":true,\"enabled\":true}", client_keep_alive);
                    } else {
                        if (tmp_fd >= 0) unlink(tmp_path);
                        unlink(mode_path);
                        send_response_ka(fd, "500 Internal Server Error",
                                      "application/json",
                                      "{\"ok\":false,\"error\":\"write failed\"}", client_keep_alive);
                    }
                    free(json);
                    cJSON_Delete(normalized);
                }
            } else {
                send_response_ka(fd, "400 Bad Request", "application/json",
                              "{\"ok\":false,\"error\":\"invalid game request\"}", client_keep_alive);
            }
            cJSON_Delete(root);
            free(body);
            return finish_response(fd, client_keep_alive);
        }
        if (strcmp(path, "/api/game/rescue") == 0) {
            char mode_path[512];
            char rescue_path[512];
            bool paths_ok =
                flow_temp_path(mode_path, sizeof(mode_path), "game_mode") == 0 &&
                flow_temp_path(rescue_path, sizeof(rescue_path), "game_rescue") == 0;
            if (!paths_ok || access(mode_path, F_OK) != 0) {
                send_response_ka(fd, "409 Conflict", "application/json",
                              "{\"ok\":false,\"error\":\"game mode inactive\"}", client_keep_alive);
            } else {
                FILE* f = fopen(rescue_path, "w");
                bool written = f && fputs("nearest_lane\n", f) != EOF;
                if (f && fclose(f) != 0) written = false;
                if (written) {
                    send_response_ka(fd, "200 OK", "application/json",
                                  "{\"ok\":true}", client_keep_alive);
                } else {
                    send_response_ka(fd, "500 Internal Server Error",
                                  "application/json",
                                  "{\"ok\":false,\"error\":\"request failed\"}", client_keep_alive);
                }
            }
            return finish_response(fd, client_keep_alive);
        }
        if (strcmp(path, "/api/environment") == 0) {
            char* body = read_post_body(fd, req, req_len, 1024);
            cJSON* root = body ? cJSON_Parse(body) : NULL;
            cJSON* lighting = root
                ? cJSON_GetObjectItemCaseSensitive(root, "lighting") : NULL;
            cJSON* weather = root
                ? cJSON_GetObjectItemCaseSensitive(root, "weather") : NULL;
            cJSON* visibility = root
                ? cJSON_GetObjectItemCaseSensitive(root, "visibility_m") : NULL;
            bool valid_light = cJSON_IsString(lighting) &&
                (strcmp(lighting->valuestring, "day") == 0 ||
                 strcmp(lighting->valuestring, "dawn") == 0 ||
                 strcmp(lighting->valuestring, "morning") == 0 ||
                 strcmp(lighting->valuestring, "noon") == 0 ||
                 strcmp(lighting->valuestring, "afternoon") == 0 ||
                 strcmp(lighting->valuestring, "dusk") == 0 ||
                 strcmp(lighting->valuestring, "night") == 0);
            bool valid_weather = cJSON_IsString(weather) &&
                (strcmp(weather->valuestring, "clear") == 0 ||
                 strcmp(weather->valuestring, "cloudy") == 0 ||
                 strcmp(weather->valuestring, "overcast") == 0 ||
                 strcmp(weather->valuestring, "rain") == 0 ||
                 strcmp(weather->valuestring, "storm") == 0 ||
                 strcmp(weather->valuestring, "snow") == 0 ||
                 strcmp(weather->valuestring, "fog") == 0 ||
                 strcmp(weather->valuestring, "sandstorm") == 0);
            bool valid_visibility = cJSON_IsNumber(visibility) &&
                visibility->valuedouble >= 10.0 && visibility->valuedouble <= 5000.0;
            if (valid_light && valid_weather && valid_visibility) {
                char* normalized = cJSON_PrintUnformatted(root);
                char tmp_path[512];
                char environment_path[512];
                bool temp_paths_ok =
                    flow_temp_path(tmp_path, sizeof(tmp_path),
                                   "flow_environment.json.tmp.XXXXXX") == 0 &&
                    flow_temp_path(environment_path, sizeof(environment_path),
                                   "flow_environment.json") == 0;
                int tmp_fd = normalized && temp_paths_ok ? mkstemp(tmp_path) : -1;
                FILE* f = tmp_fd >= 0 ? fdopen(tmp_fd, "w") : NULL;
                bool written = f && fputs(normalized, f) != EOF &&
                               fflush(f) == 0;
                if (f && fclose(f) != 0) written = false;
                if (tmp_fd >= 0 && !f) close(tmp_fd);
                bool installed = written && temp_paths_ok &&
                    rename(tmp_path, environment_path) == 0;
                if (installed) {
                    send_response_ka(fd, "200 OK", "application/json", "{\"ok\":true}", client_keep_alive);
                } else {
                    if (tmp_fd >= 0) unlink(tmp_path);
                    send_response_ka(fd, "500 Internal Server Error", "application/json",
                                  "{\"ok\":false,\"error\":\"write failed\"}", client_keep_alive);
                }
                free(normalized);
            } else {
                send_response_ka(fd, "400 Bad Request", "application/json",
                              "{\"ok\":false,\"error\":\"invalid environment\"}", client_keep_alive);
            }
            cJSON_Delete(root);
            free(body);
            return finish_response(fd, client_keep_alive);
        }
        if (strcmp(path, "/api/training/start") == 0 ||
            strcmp(path, "/api/training/promote") == 0) {
            char* body = read_post_body(fd, req, req_len, 8192);
            if (body) {
                const char* cmd = (strcmp(path, "/api/training/start") == 0)
                                  ? "train-start" : "promote";
                exec_modelctl(fd, cmd, body, ms, client_keep_alive);
                free(body);
                return client_keep_alive;
            }
            send_response_ka(fd, "400 Bad Request", "application/json",
                          "{\"ok\":false,\"error\":\"failed to read body\"}",
                          client_keep_alive);
            return finish_response(fd, client_keep_alive);
        }
        if (strcmp(path, "/api/ops/run") == 0) {
            char* body = read_post_body(fd, req, req_len, 16384);
            if (body) {
                exec_opsctl(fd, "run", body, ms, client_keep_alive);
                free(body);
                return client_keep_alive;
            }
            send_response_ka(fd, "400 Bad Request", "application/json",
                          "{\"ok\":false,\"error\":\"failed to read body\"}",
                          client_keep_alive);
            return finish_response(fd, client_keep_alive);
        }
        /* POST /api/vis/health → 可视化前端 PHM 上报。
         * 前端 PerfMonitor 每 5s POST {fps, tier, drawCalls, jank, ts}。
         * 把可视化注册成 health 节点 "vis"，让 /api/debug/nodes 与监控系统
         * 能感知渲染健康：掉帧（fps<30）记 stall，帧耗时记 latency，可据此
         * 判定可视化模块是否卡死。 */
        if (strcmp(path, "/api/vis/health") == 0) {
            char* body = read_post_body(fd, req, req_len, 1024);
            int fps = 0;
            bool fps_valid = false;
            if (body) {
                cJSON* root = cJSON_Parse(body);
                if (root) {
                    cJSON* j = cJSON_GetObjectItemCaseSensitive(root, "fps");
                    if (cJSON_IsNumber(j) && isfinite(j->valuedouble) &&
                        j->valuedouble >= 0 && j->valuedouble <= 1000) {
                        fps = (int)j->valuedouble;
                        fps_valid = true;
                    }
                    cJSON_Delete(root);
                }
                free(body);
            }
            if (!fps_valid) {
                /* 非法上报不许 heartbeat 续命：假健康与假 live 同罪。 */
                send_response_ka(fd, "400 Bad Request", "application/json",
                              "{\"ok\":false,\"error\":\"fps required\"}", client_keep_alive);
                return finish_response(fd, client_keep_alive);
            }
            health_init();   /* 激活 health 系统（幂等） */
            health_register("vis", HEALTH_CAP_MONITOR);
            if (fps == 0) {
                /* fps=0 是合法上报（切后台 rAF 暂停）但不是健康：
                 * 记 stall 且不 heartbeat 续命，让 health 面在
                 * 阈值后如实报 stale，不许已死可视化装活。 */
                health_record_stall("vis");
                send_response_ka(fd, "200 OK", "application/json",
                              "{\"ok\":true,\"healthy\":false}", client_keep_alive);
                return finish_response(fd, client_keep_alive);
            }
            health_heartbeat("vis");
            {
                uint64_t frame_us = 1000000ULL / (uint64_t)fps;  /* 每帧耗时 */
                health_record_latency("vis", frame_us);
                if (fps < 30) health_record_stall("vis");        /* 掉帧=卡顿 */
            }
            send_response_ka(fd, "200 OK", "application/json",
                          "{\"ok\":true,\"healthy\":true}", client_keep_alive);
            return finish_response(fd, client_keep_alive);
        }
        send_response_ka(fd, "404 Not Found", "text/plain", "not found", client_keep_alive);
        return finish_response(fd, client_keep_alive);
    }

    /* GET: /api/health → liveness 与 readiness 分开报。
     * liveness=进程活着（HTTP 200，脚本轮询判活语义不变）；
     * readiness=dashboard 快照新鲜且快照自报无降级（节点全死
     * 但 monitor_node 还在发帧时 not ready，reason 明示）；
     * status=ok 要求 ready 且 IPC 未降级。生效阈值（含 env
     * 覆盖）随面暴露，运维不用猜当前口径。
     * /api/health/ready 在 not ready 时回 503 供编排探针用；
     * /api/health/live 恒 200 只报 liveness。 */
    if (strcmp(path, "/api/health") == 0 ||
        strcmp(path, "/api/health/live") == 0 ||
        strcmp(path, "/api/health/ready") == 0) {
        ReadinessDetail rd = readiness_snapshot(ms);
        double stats_age = monitor_server_stats_age_sec(ms);
        MonitorFreshnessStats fst = fresh_snapshot(ms);
        const char* control_auth = ms->control_token_invalid
            ? "invalid-token-config"
            : ms->control_token[0] ? "token"
            : ms->bind_is_loopback ? "loopback-only" : "disabled";
        char body[1408];
        snprintf(body, sizeof(body),
            "{\"status\":\"%s\",\"liveness\":\"ok\","
            "\"readiness\":\"%s\",\"readiness_reason\":\"%s\","
            "\"dashboard_ready\":%s,\"dashboard_age_sec\":%.1f,"
            "\"stats_age_sec\":%.1f,\"degrade_level\":%d,"
            "\"degrade_timed_out_count\":%d,\"degrade_node_count\":%d,"
            "\"degrade_consistent\":%s,"
            "\"ipc_degraded\":%s,\"control_auth\":\"%s\","
            "\"thresholds\":{\"dashboard_stale_sec\":%.1f,"
            "\"remote_stats_stale_sec\":%.1f,"
            "\"producer_future_skew_sec\":%d,"
            "\"exec_timeout_sec\":%.0f,"
            "\"health_stale_sec\":%d},"
            "\"rejected_payloads\":%lu,"
            "\"dashboard_rejected_schema\":%lu,"
            "\"dashboard_rejected_stale_producer\":%lu,"
            "\"dashboard_rejected_out_of_order\":%lu,"
            "\"remote_expired\":%lu,\"remote_rejected\":%lu}",
            (rd.ready && !rd.ipc_degraded) ? "ok" : "degraded",
            rd.ready ? "ready" : "not_ready", rd.reason,
            rd.dashboard_ready ? "true" : "false",
            rd.dashboard_age_sec > 1e8 ? -1.0 : rd.dashboard_age_sec,
            stats_age > 1e8 ? -1.0 : stats_age,
            rd.degrade_level, rd.degrade_timed_out, rd.degrade_node_count,
            rd.degrade_consistent ? "true" : "false",
            rd.ipc_degraded ? "true" : "false", control_auth,
            ms->dashboard_stale_sec, monitor_remote_stats_stale_sec(),
            MONITOR_PRODUCER_FUTURE_SKEW_SEC, ms->exec_timeout_sec,
            MONITOR_HEALTH_STALE_SEC,
            (unsigned long)rejected_total(&fst),
            (unsigned long)fst.dashboard_rejected_schema,
            (unsigned long)fst.dashboard_rejected_stale_producer,
            (unsigned long)fst.dashboard_rejected_out_of_order,
            (unsigned long)fst.remote_expired,
            (unsigned long)fst.remote_rejected);
        bool want_ready = strcmp(path, "/api/health/ready") == 0;
        send_response_full(fd,
                           (want_ready && !rd.ready)
                               ? "503 Service Unavailable" : "200 OK",
                           "application/json", body,
                           client_keep_alive, "no-cache",
                           true, accept_encoding);
        return finish_response(fd, client_keep_alive);
    }

    /* GET: /api/training/status → modelctl.py train-status (无 JSON body) */
    if (strcmp(path, "/api/training/status") == 0) {
        exec_modelctl(fd, "train-status", "{}", ms, client_keep_alive);
        return client_keep_alive;
    }
    if (strcmp(path, "/api/ops/status") == 0) {
        exec_opsctl(fd, "status", "{}", ms, client_keep_alive);
        return client_keep_alive;
    }

    /* GET: /api/incident/trace → 事故追溯与 EDR 关键事件结构化摘要 */
    if (strcmp(path, "/api/incident/trace") == 0) {
        const char* env_tf = getenv("FLOW_TOPOLOGY_FILE");
        const char* tf_path = (env_tf && env_tf[0]) ? env_tf : "/tmp/flow_topology.json";
        if (access(tf_path, R_OK) != 0) {
            send_response_full(fd, "404 Not Found", "application/json",
                               "{\"ok\":false,\"error\":\"topology data not found\"}",
                               client_keep_alive, "no-cache",
                               true, accept_encoding);
            return finish_response(fd, client_keep_alive);
        }
        exec_incident_trace(fd, tf_path, ms, client_keep_alive);
        return client_keep_alive;
    }

    /* Route: /api/stream → SSE
     * SSE 不走 gzip / keep-alive 复用 —— 它有自己的长连接循环，
     * 且压缩会缓冲实时数据，重现 "Waiting for data" 故障。 */
    if (strcmp(path, "/api/stream") == 0) {
        handle_sse(fd, ms);
        close(fd);
        return false;
    }

    /* Route: /api/world/layout → WorldEngine compiled 3D/Physics/Sensor manifest (gzipped) */
    if (strcmp(path, "/api/world/layout") == 0) {
        const char* wpath = getenv("FLOW_WORLD_LAYOUT_FILE");
        if (!wpath || !wpath[0]) wpath = "/tmp/flow_world_layout.json";
        size_t wlen = 0;
        char* wjson = read_file(wpath, &wlen);
        /* 指纹校验：请求带 hash= 时文件 world_hash 必须一致，
         * 不一致回 409 而不是把其它场景的布局发出去让前端
         * 校验拒绝（多实例共用 /tmp 布局文件时旧行为全程
         * 「权威布局校验未通过」横幅且无从对账）。hash 只认
         * [0-9a-fA-F] 串，防查询串注入拼进响应。 */
        if (wjson && wlen > 0) {
            const char* hp = strstr(query, "hash=");
            if (hp && (hp == query || hp[-1] == '&')) {
                char want[64] = {0};
                size_t wi = 0;
                for (const char* q = hp + 5; *q && *q != '&' &&
                     wi < sizeof(want) - 1; q++) {
                    char c = *q;
                    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                          (c >= 'A' && c <= 'F'))) { wi = 0; break; }
                    want[wi++] = c;
                }
                want[wi] = '\0';
                if (wi > 0) {
                    char needle[96];
                    snprintf(needle, sizeof(needle),
                             "\"world_hash\":\"%s\"", want);
                    if (!strstr(wjson, needle)) {
                        /* 409 带回文件当前指纹 current_hash 供前端
                         * 对账（启动期谁旧谁新、是否已对齐在途）：
                         * 只认 world_hash 后的 [0-9a-fA-F] 串，
                         * 提取失败回空串不拼未校验内容。 */
                        char cur[64] = {0};
                        const char* wp = strstr(wjson, "\"world_hash\":\"");
                        if (wp) {
                            size_t ci = 0;
                            for (const char* q = wp + 14; *q && *q != '"' &&
                                 ci < sizeof(cur) - 1; q++) {
                                char c = *q;
                                if (!((c >= '0' && c <= '9') ||
                                      (c >= 'a' && c <= 'f') ||
                                      (c >= 'A' && c <= 'F'))) {
                                    ci = 0; break;
                                }
                                cur[ci++] = c;
                            }
                            cur[ci] = '\0';
                        }
                        char body[256];
                        snprintf(body, sizeof(body),
                                 "{\"ok\":false,\"error\":\"hash_mismatch\","
                                 "\"requested_hash\":\"%s\","
                                 "\"current_hash\":\"%s\","
                                 "\"fallback\":\"client_compiler\"}",
                                 want, cur);
                        free(wjson);
                        send_response_ka(fd, "409 Conflict",
                                         "application/json", body,
                                         client_keep_alive);
                        return finish_response(fd, client_keep_alive);
                    }
                }
            }
        }
        if (!wjson || wlen == 0) {
            free(wjson);
            send_response_ka(fd, "404 Not Found", "application/json",
                             "{\"ok\":false,\"fallback\":\"client_compiler\"}",
                             client_keep_alive);
        } else {
            send_response_full_bytes(fd, "200 OK", "application/json",
                                     wjson, wlen, client_keep_alive,
                                     "no-cache", true, accept_encoding);
            free(wjson);
        }
        return finish_response(fd, client_keep_alive);
    }

    /* Route: /api/topology → JSON (prefer cached dashboard JSON) */
    if (strcmp(path, "/api/topology") == 0) {
        serve_json_snapshot(fd, ms, client_keep_alive, accept_encoding);
        return finish_response(fd, client_keep_alive);
    }

    /* Route: /api/topics → per-topic stats (local + remote) */
    if (strcmp(path, "/api/topics") == 0) {
        serve_json_snapshot(fd, ms, client_keep_alive, accept_encoding);
        return finish_response(fd, client_keep_alive);
    }

    /* ── Debug API ─────────────────────────────────────── */

    /* GET /api/debug/nodes → 节点健康 + 延迟统计 */
    if (strcmp(path, "/api/debug/nodes") == 0) {
        cJSON* root = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();

        HealthSnapshot hsnaps[HEALTH_MAX_NODES];
        int hn = health_get_all(hsnaps, HEALTH_MAX_NODES);
        for (int i = 0; i < hn; i++) {
            cJSON* n = cJSON_CreateObject();
            cJSON_AddStringToObject(n, "name", hsnaps[i].name);
            cJSON_AddNumberToObject(n, "status", hsnaps[i].status);
            cJSON_AddNumberToObject(n, "cycles", (double)hsnaps[i].total_cycles);
            cJSON_AddNumberToObject(n, "avg_latency_us", (double)hsnaps[i].avg_latency_us);
            cJSON_AddNumberToObject(n, "p99_latency_us", (double)hsnaps[i].p99_latency_us);
            cJSON_AddNumberToObject(n, "max_latency_us", (double)hsnaps[i].max_latency_us);
            cJSON_AddNumberToObject(n, "error_count", (double)hsnaps[i].error_count);
            cJSON_AddNumberToObject(n, "stall_count", (double)hsnaps[i].stall_count);
            if (hsnaps[i].status != HEALTH_OK && hsnaps[i].last_error[0]) {
                cJSON_AddStringToObject(n, "last_error", hsnaps[i].last_error);
            }
            cJSON_AddItemToArray(arr, n);
        }
        cJSON_AddItemToObject(root, "nodes", arr);
        cJSON_AddBoolToObject(root, "all_ok", health_is_all_ok());
        {
            MonitorFreshnessStats fst = fresh_snapshot(ms);
            cJSON* fr = cJSON_AddObjectToObject(root, "freshness");
            cJSON_AddNumberToObject(fr, "dashboard_accepted",
                                    (double)fst.dashboard_accepted);
            cJSON_AddNumberToObject(fr, "rejected_payloads",
                                    (double)rejected_total(&fst));
            cJSON_AddNumberToObject(fr, "dashboard_rejected_non_json",
                                    (double)fst.dashboard_rejected_non_json);
            cJSON_AddNumberToObject(fr, "dashboard_rejected_schema",
                                    (double)fst.dashboard_rejected_schema);
            cJSON_AddNumberToObject(fr, "dashboard_rejected_stale_producer",
                                    (double)fst.dashboard_rejected_stale_producer);
            cJSON_AddNumberToObject(fr, "dashboard_rejected_out_of_order",
                                    (double)fst.dashboard_rejected_out_of_order);
            cJSON_AddNumberToObject(fr, "remote_accepted",
                                    (double)fst.remote_accepted);
            cJSON_AddNumberToObject(fr, "remote_rejected",
                                    (double)fst.remote_rejected);
            cJSON_AddNumberToObject(fr, "remote_expired",
                                    (double)fst.remote_expired);
            cJSON_AddNumberToObject(fr, "remote_topic_count_clamped",
                                    (double)fst.remote_topic_count_clamped);
            cJSON_AddNumberToObject(fr, "dashboard_stale_sec",
                                    ms->dashboard_stale_sec);
            cJSON_AddNumberToObject(fr, "remote_stats_stale_sec",
                                    monitor_remote_stats_stale_sec());
        }

        char* json = cJSON_PrintUnformatted(root);
        send_response_full(fd, "200 OK", "application/json", json,
                           client_keep_alive, "no-cache",
                           true, accept_encoding);
        cJSON_free(json);
        cJSON_Delete(root);
        return finish_response(fd, client_keep_alive);
    }

    /* GET /api/debug/autotune → 自动调优器状态 */
    if (strcmp(path, "/api/debug/autotune") == 0) {
        cJSON* root = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();

        AutoTuneSnapshot tsnaps[AUTO_TUNE_MAX_NODES];
        int tn = auto_tuner_get_all(tsnaps, AUTO_TUNE_MAX_NODES);
        for (int i = 0; i < tn; i++) {
            cJSON* n = cJSON_CreateObject();
            cJSON_AddStringToObject(n, "name", tsnaps[i].name);
            cJSON_AddNumberToObject(n, "strategy", tsnaps[i].strategy);
            cJSON_AddNumberToObject(n, "current_freq_hz", tsnaps[i].current_freq_hz);
            cJSON_AddNumberToObject(n, "last_latency_us", tsnaps[i].last_latency_us);
            cJSON_AddNumberToObject(n, "avg_latency_us", tsnaps[i].avg_latency_us);
            cJSON_AddNumberToObject(n, "adjustments", (double)tsnaps[i].adjustments);
            cJSON_AddNumberToObject(n, "min_observed_hz", tsnaps[i].min_observed_hz);
            cJSON_AddNumberToObject(n, "max_observed_hz", tsnaps[i].max_observed_hz);
            cJSON_AddItemToArray(arr, n);
        }
        cJSON_AddItemToObject(root, "tuners", arr);

        char* json = cJSON_PrintUnformatted(root);
        send_response_full(fd, "200 OK", "application/json", json,
                           client_keep_alive, "no-cache",
                           true, accept_encoding);
        cJSON_free(json);
        cJSON_Delete(root);
        return finish_response(fd, client_keep_alive);
    }

    /* GET /api/debug/params → 所有注册参数及当前值 */
    if (strcmp(path, "/api/debug/params") == 0) {
        serve_json_snapshot(fd, ms, client_keep_alive, accept_encoding);
        return finish_response(fd, client_keep_alive);
    }

    /* Route: / → flowboard/index.html (from --html-path) */
    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        char* html = NULL;
        if (ms->html_path[0]) {
            html = read_file(ms->html_path, NULL);
        }
        if (html) {
            /* index.html 走 no-cache：开发期需热更新；gzip 受益有限但允许。 */
            send_response_full(fd, "200 OK", "text/html; charset=utf-8", html,
                               client_keep_alive, "no-cache",
                               true, accept_encoding);
            free(html);
        } else {
            /* Fallback: minimal embedded dashboard */
            const char* fallback =
                "<!DOCTYPE html><html><head><meta charset='UTF-8'><title>FlowBoard</title>"
                "<style>body{background:#0d1117;color:#c9d1d9;font:13px system-ui;padding:16px}"
                "h1{color:#58a6ff}a{color:#3fb950}.info{color:#8b949e;margin-top:8px}</style></head><body>"
                "<h1>⚠ FlowBoard HTML not found</h1>"
                "<p class=info>Set <code>--html-path</code> or check the tools/ directory.</p>"
                "<p><a href='/api/topology'>/api/topology</a> — JSON data</p>"
                "<p><a href='/api/stream'>/api/stream</a> — SSE live feed</p>"
                "</body></html>";
            send_response_full(fd, "200 OK", "text/html; charset=utf-8",
                               fallback, client_keep_alive, "no-cache",
                               true, accept_encoding);
        }
        return finish_response(fd, client_keep_alive);
    }

    /* Route: /js/<file> or /css/<file> → modular frontend from flowboard/ subdir.
     * Maps /js/foo.js → tools/flowboard/js/foo.js, /css/style.css → tools/flowboard/css/style.css */
    if ((strncmp(path, "/js/", 4) == 0 || strncmp(path, "/css/", 5) == 0) && ms->html_path[0]) {
        char reqpath[512];
        snprintf(reqpath, sizeof(reqpath), "%s", path);
        if (strstr(reqpath, "..") || strchr(reqpath, '\\')) {
            const char* forbidden = "{\"error\":\"forbidden\"}";
            send_response(fd, "403 Forbidden", "application/json", forbidden);
            close(fd); return false;
        }
        /* Derive parent dir from html_path, then go up once more to reach
         * tools/ (since html_path is tools/flowboard/index.html, we strip
         * "flowboard/index.html" → tools/). Then append flowboard/<rel>.
         * e.g. /js/app.js → <tools>/flowboard/js/app.js */
        char parent[512];
        snprintf(parent, sizeof(parent), "%s", ms->html_path);
        /* Strip basename (index.html) */
        char* slash = path_last_sep(parent);
        if (slash) *slash = '\0';
        /* Strip flowboard/ */
        slash = path_last_sep(parent);
        if (slash) *slash = '\0'; else parent[0] = '\0';
        char filepath[768];
        const char* rel = path + 1;  /* "/js/app.js" → "js/app.js" */
        snprintf(filepath, sizeof(filepath), "%s/flowboard/%s", parent, rel);
        char* fbuf = read_file(filepath, NULL);
        if (fbuf) {
            const char* ctype = "application/octet-stream";
            const char* dot = strrchr(filepath, '.');
            bool allow_gzip = false;
            if (dot) {
                if (strcmp(dot, ".js") == 0) {
                    ctype = "application/javascript; charset=utf-8";
                    allow_gzip = true;
                } else if (strcmp(dot, ".css") == 0) {
                    ctype = "text/css; charset=utf-8";
                    allow_gzip = true;
                } else if (strcmp(dot, ".html") == 0) {
                    ctype = "text/html; charset=utf-8";
                    allow_gzip = true;
                } else if (strcmp(dot, ".json") == 0) {
                    ctype = "application/json";
                    allow_gzip = true;
                }
            }
            /* /js/ + /css/ 走 no-cache：开发期需热更新；js/css/html/json 允许 gzip。 */
            send_response_full(fd, "200 OK", ctype, fbuf,
                               client_keep_alive, "no-cache",
                               allow_gzip, accept_encoding);
            free(fbuf);
        } else {
            const char* notfound = "{\"error\":\"not found\"}";
            send_response(fd, "404 Not Found", "application/json", notfound);
            close(fd);
            return false;
        }
        return finish_response(fd, client_keep_alive);
    }

    /* Route: /tools/<file> → static asset served from the directory that
     * contains flowboard/index.html (i.e. the repo's tools/ folder). The dashboard
     * loads three.min.js / d3.v7.min.js from here so the 3D view and topology
     * graph work offline without relying on external CDNs. */
    if (strncmp(path, "/tools/", 7) == 0 && ms->html_path[0]) {
        /* Use the already-parsed request path (query string stripped). */
        char reqpath[512];
        snprintf(reqpath, sizeof(reqpath), "%s", path);

        /* Reject path traversal — block ".." and backslash.
         * Note: the basename extraction below (strrchr) already neutralises
         * embedded '/' by only using the part after the last '/'. */
        if (strstr(reqpath, "..") || strchr(reqpath, '\\')) {
            const char* forbidden = "{\"error\":\"forbidden\"}";
            send_response(fd, "403 Forbidden", "application/json", forbidden);
            close(fd);
            return false;
        }

        /* Path relative to tools/ dir: skip the "/tools/" prefix (7 chars).
         * e.g. /tools/flowboard/models/sedan.gltf → flowboard/models/sedan.gltf
         *      /tools/three.min.js              → three.min.js */
        const char* rel = reqpath + 7;  /* after "/tools/" */
        if (*rel == '\0') rel = "index.html";

        /* Directory of html_path, stripped to the tools/ folder.
         * html_path may be tools/flowboard.html (legacy) or
         * tools/flowboard/index.html (modular) — strip basename,
         * then strip "flowboard" if present, so dir always ends at
         * the tools/ directory where three.min.js / d3.v7.min.js live. */
        char dir[512];
        snprintf(dir, sizeof(dir), "%s", ms->html_path);
        char* slash = path_last_sep(dir);
        if (slash) *slash = '\0'; else dir[0] = '\0';
        slash = path_last_sep(dir);
        if (slash && strcmp(slash + 1, "flowboard") == 0)
            *slash = '\0';

        char filepath[1024];
        snprintf(filepath, sizeof(filepath), "%s/%s", dir, rel);

        size_t file_len = 0;
        char* fbuf = read_file(filepath, &file_len);
        if (fbuf) {
            /* Content type by extension. */
            const char* ctype = "application/octet-stream";
            const char* dot = strrchr(reqpath, '.');
            bool allow_gzip = false;
            if (dot) {
                if (strcmp(dot, ".js") == 0) {
                    ctype = "application/javascript; charset=utf-8";
                    allow_gzip = true;
                } else if (strcmp(dot, ".css") == 0) {
                    ctype = "text/css; charset=utf-8";
                    allow_gzip = true;
                } else if (strcmp(dot, ".html") == 0) {
                    ctype = "text/html; charset=utf-8";
                    allow_gzip = true;
                } else if (strcmp(dot, ".json") == 0) {
                    ctype = "application/json";
                    allow_gzip = true;
                } else if (strcmp(dot, ".svg") == 0) {
                    ctype = "image/svg+xml";
                    allow_gzip = true;
                } else if (strcmp(dot, ".wasm") == 0) {
                    ctype = "application/wasm";
                } else if (strcmp(dot, ".png") == 0) {
                    ctype = "image/png";
                } else if (strcmp(dot, ".webp") == 0) {
                    ctype = "image/webp";
                } else if (strcmp(dot, ".bin") == 0) {
                    ctype = "application/octet-stream";
                } else if (strcmp(dot, ".gltf") == 0) {
                    ctype = "model/gltf+json";
                    allow_gzip = true;
                }
            }
            /* 路径分级缓存：vendor/ + models/ → immutable；其余 no-cache。
             * 缓存 + keep-alive + gzip 让 three.module.js 1243KB 二次打开近 0 字节传输。 */
            const char* cache = cache_control_for_path(reqpath);
            send_response_full_bytes(fd, "200 OK", ctype, fbuf, file_len,
                                     client_keep_alive, cache,
                                     allow_gzip, accept_encoding);
            free(fbuf);
        } else {
            const char* notfound = "{\"error\":\"not found\"}";
            send_response(fd, "404 Not Found", "application/json", notfound);
            close(fd);
            return false;
        }
        return finish_response(fd, client_keep_alive);
    }

    /* 404 */
    const char* notfound = "{\"error\":\"not found\"}";
    send_response(fd, "404 Not Found", "application/json", notfound);
    close(fd);
    return false;
}

/* ── 连接分帧（R6）：carryover + 头上限 ───────────────────
 * 此前 handle_client 单次缓冲 4KiB 读头、dispatch 后整段
 * 丢弃：一次 read 过读到的 pipelined 第二请求被静默吞掉
 * （同连接连发两 GET 只回一个响应），大 cookie 头超
 * 4KiB 被当畸形 403。现口径：
 *   - 头区上限 MONITOR_MAX_HEADER_BYTES（16KiB），超限回
 *     431 点名并关连接（drain 后关，防 RST 吞响应）；
 *   - 按 Content-Length 分帧预读完整 body（上限
 *     MONITOR_MAX_BODY_BYTES，与 read_post_body 路由上限
 *     最大者对齐），消费长度 = 头长 + body 长，缓冲里
 *     超出部分是下一请求的 carryover，原样喂下一轮；
 *   - CL 畸形/超上限/重复 CL/TE 时分帧未知：截断到头区
 *     交 guard/read_post_body 拒收并关连接，不猜边界；
 *   - Accept-Encoding/Connection/版本只认本请求头区，
 *     不许 body 或下一请求的头串话。 */
static size_t find_header_end(const char* buf, size_t len) {
    if (len < 4) return 0;
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n')
            return i + 4;
    }
    return 0;
}

static bool header_region_has_bare_lf(const char* buf, size_t len) {
    for (size_t i = 0; i < len; i++)
        if (buf[i] == '\n' && (i == 0 || buf[i - 1] != '\r'))
            return true;
    return false;
}

/* Connection 头按逗号 token 判（"close" 子串会误认
 * "closed" 之类值，R6 顺手收口）。 */
static bool connection_has_token(const char* value, const char* token) {
    size_t tlen = strlen(token);
    const char* p = value;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        const char* e = p;
        while (*e && *e != ',') e++;
        const char* tend = e;
        while (tend > p && (tend[-1] == ' ' || tend[-1] == '\t')) tend--;
        if ((size_t)(tend - p) == tlen &&
            strncasecmp(p, token, tlen) == 0)
            return true;
        p = *e ? e + 1 : e;
    }
    return false;
}

/* 回完错误响应后 drain 再关：内核接收缓冲里还有未读字节
 * 时直接 close 会发 RST，客户端可能把已发的 431/400 响应
 * 一并丢弃。shutdown 写端让对端先看到响应+EOF，再有界
 * drain（200ms 静默或 256KiB 上限）后关。 */
static void close_after_drain(int fd) {
#ifndef _WIN32
    shutdown(fd, SHUT_WR);
    struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char tmp[4096];
    size_t drained = 0;
    while (drained < 262144) {
        ssize_t r = read(fd, tmp, sizeof(tmp));
        if (r <= 0) break;
        drained += (size_t)r;
    }
#endif
    close(fd);
}

/* handle_client: 每连接一个线程，HTTP/1.1 keep-alive +
 * pipelining 循环。分帧已知（CL 合法或无 CL）且客户端
 * 愿意复用时 POST/GET 都保持连接，carryover 字节喂下一
 * 轮；分帧未知/guard 403/畸形/SSE 关连接。 */
static void handle_client(int fd, MonitorServer* ms) {
    char* buf = (char*)malloc(MONITOR_CONN_BUF_BYTES + 1);
    char* pending = (char*)malloc(MONITOR_CONN_BUF_BYTES + 1);
    if (!buf || !pending) {
        free(buf); free(pending); close(fd); return;
    }
    size_t buf_len = 0;
    buf[0] = '\0';
    while (true) {
        if (!ms->running) { close(fd); break; }
        size_t header_len = 0;
        uint64_t header_deadline_us = clock_now_monotonic_wall_us() +
                                      5000000ULL;
        while (!(header_len = find_header_end(buf, buf_len))) {
            if (buf_len >= MONITOR_MAX_HEADER_BYTES) {
                /* 头区在上限内无结束标记：头本身超限（431），
                 * 不是畸形（403）。 */
                send_response(fd, "431 Request Header Fields Too Large",
                              "application/json",
                              "{\"ok\":false,\"error\":"
                              "\"request header too large\"}");
                close_after_drain(fd);
                free(buf); free(pending);
                return;
            }
            if (header_region_has_bare_lf(buf, buf_len))
                break;  /* 畸形，交 guard 403 */
            if (buf_len == 0) {
                /* 等待下一请求：5s 空闲超时，每 500ms 查
                 * running 以便停服快速退出。carryover 已有
                 * 字节时不走这里（buf_len>0 直接分帧）。 */
                bool has_data = false;
                for (int i = 0; i < 10 && ms->running; i++) {
                    fd_set rfds;
                    FD_ZERO(&rfds);
                    FD_SET(fd, &rfds);
                    struct timeval tv = { .tv_sec = 0,
                                          .tv_usec = 500000 };
                    int sret = select(fd + 1, &rfds, NULL, NULL, &tv);
                    if (sret > 0) { has_data = true; break; }
                    if (sret < 0 && errno != EINTR) break;
                }
                if (!has_data || !ms->running) {
                    close(fd); free(buf); free(pending); return;
                }
                header_deadline_us = clock_now_monotonic_wall_us() +
                                     5000000ULL;
            } else {
                if (!ms->running) {
                    close(fd); free(buf); free(pending); return;
                }
                if (clock_now_monotonic_wall_us() >= header_deadline_us)
                    break;  /* 头不完整，交 guard 403 */
                fd_set rfds;
                FD_ZERO(&rfds);
                FD_SET(fd, &rfds);
                struct timeval tv = { .tv_sec = 0, .tv_usec = 500000 };
                int sret = select(fd + 1, &rfds, NULL, NULL, &tv);
                if (sret == 0) continue;
                if (sret < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
            }
            ssize_t r = read(fd, buf + buf_len,
                             MONITOR_CONN_BUF_BYTES - buf_len);
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (r == 0) break;  /* EOF：已有字节交 guard 判定 */
            buf_len += (size_t)r;
            buf[buf_len] = '\0';
        }
        if (buf_len == 0) { close(fd); break; }
        buf[buf_len] = '\0';
        if (header_len > MONITOR_MAX_HEADER_BYTES) {
            send_response(fd, "431 Request Header Fields Too Large",
                          "application/json",
                          "{\"ok\":false,\"error\":"
                          "\"request header too large\"}");
            close_after_drain(fd);
            free(buf); free(pending);
            return;
        }

        bool framing_ok = false;
        size_t body_len = 0;
        size_t consumed = buf_len;
        if (header_len > 0) {
            /* 头区内嵌 NUL：C 字符串解析会在 NUL 处截断，
             * 后面的头对 guard 不可见（重复 Host/CL 可藏
             * 在 NUL 后），长度感知检查在 dispatch 前做。 */
            if (memchr(buf, '\0', header_len) != NULL) {
                guard_403(fd, "malformed header");
                free(buf); free(pending);
                return;
            }
            if (header_count(buf, "Content-Length") <= 1 &&
                header_count(buf, "Transfer-Encoding") == 0) {
                char cl_buf[32];
                if (!header_value(buf, "Content-Length", cl_buf,
                                  sizeof(cl_buf))) {
                    framing_ok = true;  /* 无 CL：body 长 0 */
                } else if (parse_content_length_value(
                               cl_buf, MONITOR_MAX_BODY_BYTES,
                               &body_len)) {
                    framing_ok = true;
                }
            }
            if (framing_ok) {
                consumed = header_len + body_len;
                if (buf_len < consumed) {
                    /* Expect: 100-continue 客户端等 interim
                     * 才发 body，不回它就只能等超时。 */
                    char expect_hdr[64];
                    /* 重复 Expect 由 guard 403（R7），interim
                     * 100 只对单 Expect 发，不先认首胜再拒。 */
                    if (header_count(buf, "Expect") == 1 &&
                        header_value(buf, "Expect", expect_hdr,
                                     sizeof(expect_hdr)) &&
                        strcasecmp(expect_hdr, "100-continue") == 0) {
                        static const char kContinue[] =
                            "HTTP/1.1 100 Continue\r\n\r\n";
                        safe_write(fd, kContinue, sizeof(kContinue) - 1);
                    }
                }
                /* 预读完整 body：慢 body 以 5s 无进展为界
                 * （与此前 SO_RCVTIMEO 单次读口径一致），
                 * EOF/超时回 400 不 dispatch（半截 body 不
                 * 许触发副作用）。read 可过读下一请求，
                 * 超出 consumed 的字节即 carryover。 */
                uint64_t last_progress_us =
                    clock_now_monotonic_wall_us();
                bool body_failed = false;
                while (buf_len < consumed) {
                    if (!ms->running) {
                        close(fd); free(buf); free(pending); return;
                    }
                    if (clock_now_monotonic_wall_us() -
                            last_progress_us >= 5000000ULL) {
                        body_failed = true; break;
                    }
                    fd_set rfds;
                    FD_ZERO(&rfds);
                    FD_SET(fd, &rfds);
                    struct timeval tv = { .tv_sec = 0,
                                          .tv_usec = 500000 };
                    int sret = select(fd + 1, &rfds, NULL, NULL, &tv);
                    if (sret == 0) continue;
                    if (sret < 0) {
                        if (errno == EINTR) continue;
                        body_failed = true; break;
                    }
                    ssize_t r = read(fd, buf + buf_len,
                                     MONITOR_CONN_BUF_BYTES - buf_len);
                    if (r < 0) {
                        if (errno == EINTR) continue;
                        body_failed = true; break;
                    }
                    if (r == 0) { body_failed = true; break; }
                    buf_len += (size_t)r;
                    buf[buf_len] = '\0';
                    last_progress_us = clock_now_monotonic_wall_us();
                }
                if (body_failed) {
                    send_response(fd, "400 Bad Request",
                                  "application/json",
                                  "{\"ok\":false,\"error\":"
                                  "\"failed to read body\"}");
                    close_after_drain(fd);
                    free(buf); free(pending);
                    return;
                }
            } else {
                /* 分帧未知：截断到头区，body/下一请求字节不
                 * 许串进本请求解析；dispatch 拒收后关连接。 */
                consumed = header_len;
            }
        }

        /* Accept-Encoding / Connection 只认本请求头区
         * （header_value 停在空行），不扫 body/carryover。 */
        char accept_encoding[64] = {0};
        char connection_hdr[512] = {0};
        if (header_len > 0) {
            header_value(buf, "Accept-Encoding", accept_encoding,
                         sizeof(accept_encoding));
            header_value(buf, "Connection", connection_hdr,
                         sizeof(connection_hdr));
        }
        bool http11 = false;
        {
            const char* eol = strstr(buf, "\r\n");
            if (eol && eol - buf >= 9 &&
                memcmp(eol - 9, " HTTP/1.1", 9) == 0)
                http11 = true;
        }
        bool client_keep_alive = http11;
        if (connection_has_token(connection_hdr, "keep-alive"))
            client_keep_alive = true;
        if (connection_has_token(connection_hdr, "close"))
            client_keep_alive = false;  /* 冲突时 close 胜，fail-closed */
        bool keep_open = client_keep_alive && framing_ok;

        size_t leftover_len = (framing_ok && buf_len > consumed)
                                  ? buf_len - consumed : 0;
        if (leftover_len > 0)
            memcpy(pending, buf + consumed, leftover_len);
        buf[consumed] = '\0';
        bool stay_open = dispatch_request(fd, ms, buf,
                                          (ssize_t)consumed,
                                          accept_encoding, keep_open);
        if (!stay_open) break;  /* dispatch_request 已 close(fd) */
        /* carryover 喂下一轮：哪怕只是半个下一请求头，
         * 分段读循环会继续补齐，不丢字节。 */
        if (leftover_len > 0)
            memcpy(buf, pending, leftover_len);
        buf_len = leftover_len;
        buf[buf_len] = '\0';
    }
    free(buf);
    free(pending);
}

/* ── Server thread ───────────────────────────────────────── */

/* Per-connection context passed to the client handler thread. */
typedef struct {
    int            fd;
    MonitorServer* ms;
} ClientCtx;

static void* client_thread_fn(void* arg) {
    fp_env_init();  /* FTZ/DAZ：线程入口兜底，防 denormal 进 JSON 触发 glibc strtod 断言 */
    ClientCtx* ctx = (ClientCtx*)arg;
    MonitorServer* ms = ctx->ms;
    handle_client(ctx->fd, ms);
    free(ctx);
    pthread_mutex_lock(&ms->client_mutex);
    ms->active_clients--;
    pthread_mutex_unlock(&ms->client_mutex);
    return NULL;
}

static void* server_thread_fn(void* arg) {
    fp_env_init();  /* FTZ/DAZ：线程入口兜底，防 denormal 进 JSON 触发 glibc strtod 断言 */
    MonitorServer* ms = (MonitorServer*)arg;

    ms->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (ms->listen_fd < 0) return NULL;

    int reuse = 1;
    setsockopt(ms->listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr = { .sin_family = AF_INET,
                                .sin_port = htons((uint16_t)ms->port) };
    if (inet_pton(AF_INET, ms->bind_addr, &addr.sin_addr) != 1) {
        /* Fall back to loopback if the configured address is invalid. */
        fprintf(stderr, "[monitor_server] WARN: invalid bind address '%s', "
                        "falling back to 127.0.0.1\n", ms->bind_addr);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        snprintf(ms->bind_addr, sizeof(ms->bind_addr), "%s", "127.0.0.1");
    }
    if (bind(ms->listen_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(ms->listen_fd);
        return NULL;
    }
    listen(ms->listen_fd, MONITOR_MAX_CLIENTS);

    printf("[monitor_server] Listening on http://%s:%d\n", ms->bind_addr, ms->port);
    printf("[monitor_server] Endpoints: /  /api/topology  /api/topics  /api/stream\n");

    while (ms->running) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(ms->listen_fd, &fds);
        struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };

        if (select(ms->listen_fd + 1, &fds, NULL, NULL, &tv) > 0) {
            int client = accept(ms->listen_fd, NULL, NULL);
            if (client < 0) continue;

            /* 为 socket 设置接收与发送超时（5s 兜底防死锁） */
            struct timeval tv_sock = { .tv_sec = 5, .tv_usec = 0 };
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv_sock, sizeof(tv_sock));
            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv_sock, sizeof(tv_sock));

            /* Hard cap concurrent client handlers (SSE connections can be long-lived).
             * listen(backlog) is not a concurrency limit, so enforce it explicitly
             * to avoid unbounded detached-thread growth under connection storms. */
            bool reject_client = false;
            pthread_mutex_lock(&ms->client_mutex);
            if (ms->active_clients >= MONITOR_MAX_CLIENTS) {
                reject_client = true;
            }
            pthread_mutex_unlock(&ms->client_mutex);
            if (reject_client) {
                static const char kBusyResp[] =
                    "HTTP/1.1 503 Service Unavailable\r\n"
                    "Connection: close\r\n"
                    "Content-Type: text/plain\r\n"
                    "Content-Length: 22\r\n\r\n"
                    "too many connections\n";
                ssize_t wr = write(client, kBusyResp, sizeof(kBusyResp) - 1);
                (void)wr;
                close(client);
                continue;
            }

            /* Handle each connection in its own detached thread so that a
             * long-lived SSE stream (/api/stream) cannot block the accept
             * loop — otherwise a single open dashboard tab would monopolise
             * the server and every subsequent request (page reload, new tab,
             * /api/topology, static assets) would hang. */
            ClientCtx* ctx = (ClientCtx*)malloc(sizeof(ClientCtx));
            if (!ctx) { close(client); continue; }
            ctx->fd = client;
            ctx->ms = ms;

            pthread_mutex_lock(&ms->client_mutex);
            ms->active_clients++;
            pthread_mutex_unlock(&ms->client_mutex);

            pthread_t th;
            if (pthread_create(&th, NULL, client_thread_fn, ctx) != 0) {
                /* Thread creation failed — fall back to inline handling so the
                 * request is still served. Note: this reverts to the old
                 * blocking behaviour for this connection, so an SSE stream here
                 * could still stall the accept loop. Log it so operators can
                 * spot resource exhaustion. */
                fprintf(stderr,
                        "[monitor_server] WARN: pthread_create failed, handling "
                        "connection inline (may block)\n");
                free(ctx);
                pthread_mutex_lock(&ms->client_mutex);
                ms->active_clients--;
                pthread_mutex_unlock(&ms->client_mutex);
                handle_client(client, ms);
            } else {
                pthread_detach(th);
            }
        }
    }
    close(ms->listen_fd);
    return NULL;
}

/* ══════════════════════════════════════════════════════════ */
/* Public API                                                  */
/* ══════════════════════════════════════════════════════════ */

MonitorServer* monitor_server_create(MessageBus* bus, DiscoveryManager* discovery,
                                     int port, const char* html_path) {
    MonitorServer* ms = (MonitorServer*)calloc(1, sizeof(MonitorServer));
    ms->bus       = bus;
    ms->discovery = discovery;
    ms->port      = port > 0 ? port : 8800;
    /* Listen address: default to loopback (127.0.0.1) so the dashboard is not
     * exposed on all interfaces by default. Override with FLOWMOND_BIND_ADDR
     * (e.g. "0.0.0.0" for container/remote access). */
    {
        const char* env = getenv("FLOWMOND_BIND_ADDR");
        snprintf(ms->bind_addr, sizeof(ms->bind_addr), "%s",
                 (env && env[0]) ? env : "127.0.0.1");
    }
    ms->bind_is_loopback = addr_is_loopback(ms->bind_addr);
    ms->last_degrade_level = -1;
    ms->last_degrade_timed_out = -1;
    ms->last_degrade_node_count = -1;
    ms->last_degrade_consistent = false;
    /* 新鲜度阈值默认单源表常量，env 覆盖钳制（测试/运维调优，
     * 不许调到把 stale 判据调没）。 */
    ms->dashboard_stale_sec = env_sec_clamped(
        "FLOWMOND_DASHBOARD_STALE_SEC", MONITOR_DASHBOARD_STALE_SEC, 1, 60);
    /* remote stale 生效值走单源函数 monitor_remote_stats_stale_sec()
     * （与 monitor_node 同口径，R4）；此处只借 env_sec_clamped
     * 对非法配置出声，不存第二份值。 */
    (void)env_sec_clamped("FLOWMOND_REMOTE_STATS_STALE_SEC",
                          MONITOR_REMOTE_STATS_STALE_SEC, 1, 300);
    ms->exec_timeout_sec = env_sec_clamped(
        "FLOWMOND_EXEC_TIMEOUT_SEC", MONITOR_EXEC_TIMEOUT_SEC, 1, 120);
    {
        const char* tok = getenv("FLOWMOND_CONTROL_TOKEN");
        if (tok && tok[0]) {
            if (strlen(tok) >= sizeof(ms->control_token)) {
                /* 超长不许静默截断成另一个 token（运维以为设了
                 * A、实际生效 A 的前缀）：显式报错 + 敏感面
                 * fail-closed，直到配置改对。 */
                ms->control_token_invalid = true;
                fprintf(stderr, "[monitor_server] ERROR: "
                        "FLOWMOND_CONTROL_TOKEN 超长（%zu >= %zu），"
                        "控制/exec 面已 fail-closed，请改短 token\n",
                        strlen(tok), sizeof(ms->control_token));
            } else {
                snprintf(ms->control_token, sizeof(ms->control_token),
                         "%s", tok);
            }
        }
    }
    if (!ms->bind_is_loopback && !ms->control_token[0]) {
        fprintf(stderr, "[monitor_server] WARN: bind %s 非 loopback 且未设 "
                "FLOWMOND_CONTROL_TOKEN，控制 POST 将被拒绝\n", ms->bind_addr);
    }
    if (html_path && html_path[0])
        snprintf(ms->html_path, sizeof(ms->html_path), "%s", html_path);
    pthread_mutex_init(&ms->remote_mutex, NULL);
    pthread_mutex_init(&ms->cached_mutex, NULL);
    pthread_cond_init(&ms->cached_cond, NULL);
    pthread_mutex_init(&ms->client_mutex, NULL);
    pthread_mutex_init(&ms->route_demo_mutex, NULL);
    pthread_mutex_init(&ms->freshness_mutex, NULL);
    return ms;
}

void monitor_server_start(MonitorServer* ms) {
    if (!ms || ms->running) return;

    /* A browser tab closing/reloading mid-response (very common with the
     * long-lived /api/stream SSE connection, and more likely to happen the
     * more dashboard tabs are open at once) makes write() hit a socket the
     * peer has already closed. Without this, the default SIGPIPE disposition
     * kills the *entire* process on the first such write — taking down the
     * dashboard for every other connected tab too. Ignoring it here makes
     * write() return -1/EPIPE instead, which handle_sse()/handle_client()
     * already check for and handle by closing just that one connection. */
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif

    ms->running = true;
    pthread_create(&ms->server_thread, NULL, server_thread_fn, ms);
}

void monitor_server_stop(MonitorServer* ms) {
    if (!ms || !ms->running) return;
    ms->running = false;
    pthread_join(ms->server_thread, NULL);

    /* Wait for in-flight per-connection handler threads (SSE streams check
     * ms->running every ~500ms) to finish so they don't touch a freed struct. */
    #define MONITOR_SHUTDOWN_WAIT_ITERS 200  /* 200 * 10ms = ~2s max */
    for (int i = 0; i < MONITOR_SHUTDOWN_WAIT_ITERS; i++) {
        pthread_mutex_lock(&ms->client_mutex);
        int n = ms->active_clients;
        pthread_mutex_unlock(&ms->client_mutex);
        if (n <= 0) break;
        usleep(10000);
    }
    #undef MONITOR_SHUTDOWN_WAIT_ITERS
#ifndef _WIN32
    /* sim/run demo 回收（R5/R6）：本实例 demo 整组回收，
     * 锁外等待、组长已回收仍信号整组，见 route_demo_stop。 */
    route_demo_stop(ms);
#endif
    printf("[monitor_server] Stopped\n");
}

void monitor_server_destroy(MonitorServer* ms) {
    if (!ms) return;
    if (ms->running) monitor_server_stop(ms);
    pthread_mutex_destroy(&ms->cached_mutex);
    pthread_cond_destroy(&ms->cached_cond);
    if (ms->cached_json) { free(ms->cached_json); ms->cached_json = NULL; }
    pthread_mutex_destroy(&ms->remote_mutex);
    pthread_mutex_destroy(&ms->client_mutex);
    pthread_mutex_destroy(&ms->route_demo_mutex);
    pthread_mutex_destroy(&ms->freshness_mutex);
    free(ms);
}

void monitor_server_inject_remote_stats(MonitorServer* ms, const StatsPacket* pkt) {
    if (!ms || !pkt) return;

    /* 畸形包先取界再入槽：topic_count 不与容量取界会越界读；
     * source_name/topic 可能无 NUL（IPC 对端不可信），一律
     * 有界拷贝并强制终止。 */
    StatsPacket clean = *pkt;
    clean.source_name[sizeof(clean.source_name) - 1] = '\0';
    if (!clean.source_name[0]) {
        fresh_bump(ms, &ms->fresh_stats.remote_rejected);
        return;
    }
    bool clamped = false;
    if (clean.topic_count > STATS_BRIDGE_MAX_TOPICS) {
        clean.topic_count = STATS_BRIDGE_MAX_TOPICS;
        clamped = true;
    }
    for (uint32_t i = 0; i < clean.topic_count; i++)
        clean.topics[i].topic[sizeof(clean.topics[i].topic) - 1] = '\0';

    /* 生产者时间戳校验：旧包/未来包不刷新死源。0=无时间戳旧包
     * 直接拒收计数（仓内生产者均已带戳；按接收时刻刷新会让
     * 旧包无限回放、死源永生）。source_name 自报无认证，信任
     * 域见 monitor_freshness.h。 */
    uint64_t now_mono_us = clock_now_monotonic_wall_us();
    uint64_t anchor_us = now_mono_us;
    double now_rt = (double)clock_now_realtime_us() / 1000000.0;
    double producer_ts = (double)clean.producer_timestamp_sec;
    double age = now_rt - producer_ts;
    if (clean.producer_timestamp_sec == 0 ||
        age > monitor_remote_stats_stale_sec() ||
        age < -(double)MONITOR_PRODUCER_FUTURE_SKEW_SEC) {
        fresh_bump(ms, &ms->fresh_stats.remote_rejected);
        return;
    }
    if (age > 0) {
        uint64_t age_us = (uint64_t)(age * 1000000.0);
        anchor_us = now_mono_us > age_us ? now_mono_us - age_us : 0;
    }
    /* 有效生产者时刻钳到接收时刻：未来包不毒化同源单调门。 */
    double effective_ts = producer_ts < now_rt ? producer_ts : now_rt;

    pthread_mutex_lock(&ms->remote_mutex);
    /* 分配前先过期扫描：8 个死源占满且无人读 summary/SSE 时，
     * 新源不许被死槽挡在门外（过期只计一次）。阈值取一次快照。 */
    const double remote_stale_sec = monitor_remote_stats_stale_sec();
    for (int i = 0; i < ms->remote_count; i++) {
        RemoteSource* src = &ms->remote[i];
        if (!src->valid) continue;
        double src_age = now_mono_us > src->received_us
            ? (double)(now_mono_us - src->received_us) / 1000000.0 : 0.0;
        if (src_age > remote_stale_sec) {
            src->valid = false;
            fresh_bump(ms, &ms->fresh_stats.remote_expired);
        }
    }
    RemoteSource* slot = NULL;
    for (int i = 0; i < ms->remote_count; i++) {
        if (strcmp(ms->remote[i].source_name, clean.source_name) == 0) {
            slot = &ms->remote[i];
            break;
        }
    }
    /* 同源旧包回放：生产者时刻倒退的包拒收，不盖新计数、
     * 不把锚点拉回去（槽已过期时允许重锚）。 */
    if (slot && slot->valid && effective_ts < slot->producer_ts - 0.001) {
        pthread_mutex_unlock(&ms->remote_mutex);
        fresh_bump(ms, &ms->fresh_stats.remote_rejected);
        return;
    }
    if (!slot) {
        for (int i = 0; i < ms->remote_count; i++) {
            if (!ms->remote[i].valid) { slot = &ms->remote[i]; break; }
        }
    }
    if (!slot && ms->remote_count < MONITOR_MAX_REMOTE_SRCS) {
        slot = &ms->remote[ms->remote_count++];
    }
    bool accepted = false;
    if (slot) {
        snprintf(slot->source_name, sizeof(slot->source_name),
                 "%s", clean.source_name);
        slot->pkt = clean;
        slot->valid = true;
        slot->received_us = anchor_us;
        slot->producer_ts = effective_ts;
        accepted = true;
    }
    pthread_mutex_unlock(&ms->remote_mutex);

    if (!accepted) {
        /* 槽满拒收不许刷新 freshness：没收下的数据不算活着。 */
        fresh_bump(ms, &ms->fresh_stats.remote_rejected);
        return;
    }
    pthread_mutex_lock(&ms->freshness_mutex);
    if (anchor_us > ms->last_stats_data_us)
        ms->last_stats_data_us = anchor_us;  /* activity 年龄只许单调 */
    ms->fresh_stats.remote_accepted++;
    if (clamped) ms->fresh_stats.remote_topic_count_clamped++;
    pthread_mutex_unlock(&ms->freshness_mutex);
}

void monitor_server_get_remote_stats_summary(MonitorServer* ms,
                                             uint32_t* topic_count,
                                             uint64_t* publish_count,
                                             uint64_t* deliver_count,
                                             uint64_t* drop_count) {
    uint32_t topics = 0;
    uint64_t published = 0, delivered = 0, dropped = 0;
    if (ms) {
        uint64_t now_us = clock_now_monotonic_wall_us();
        const double remote_stale_sec = monitor_remote_stats_stale_sec();
        pthread_mutex_lock(&ms->remote_mutex);
        for (int r = 0; r < ms->remote_count; r++) {
            RemoteSource* src = &ms->remote[r];
            if (!src->valid) continue;
            double age = now_us > src->received_us
                ? (double)(now_us - src->received_us) / 1000000.0 : 0.0;
            if (age > remote_stale_sec) {
                /* 死源过期：计数不再累加，过期只计一次。 */
                src->valid = false;
                fresh_bump(ms, &ms->fresh_stats.remote_expired);
                continue;
            }
            uint32_t n = src->pkt.topic_count;
            if (n > STATS_BRIDGE_MAX_TOPICS) n = STATS_BRIDGE_MAX_TOPICS;
            topics += n;
            for (uint32_t i = 0; i < n; i++) {
                published += src->pkt.topics[i].publish_count;
                delivered += src->pkt.topics[i].deliver_count;
                dropped += src->pkt.topics[i].drop_count;
            }
        }
        pthread_mutex_unlock(&ms->remote_mutex);
    }
    if (topic_count) *topic_count = topics;
    if (publish_count) *publish_count = published;
    if (deliver_count) *deliver_count = delivered;
    if (drop_count) *drop_count = dropped;
}

/* dashboard 注入 schema（生产者契约，monitor_node/bag_demo）：
 * 根对象 + self 非空字符串 + timestamp 有限正数（realtime 秒）
 * + nodes 数组 + metrics 对象。保留信封字段 source/stale/
 * age_sec 不许生产者自带（重复键后写覆盖信封=伪造 live）。
 * topic 字段若出现必须等于 DASHBOARD_BRIDGE_TOPIC，错 topic
 * 的合法 JSON 不许刷新 live。空对象/任意合法 JSON 在此拒收。 */
/* 重复键：cJSON 校验取首个同名字段、前端 JSON.parse 取末个，
 * 校验与下发错位（重复 nodes/self/timestamp 可绕 schema）。
 * 顶层与 metrics/degrade（readiness 判定读它）重复键一律拒。 */
static bool json_object_has_duplicate_keys(cJSON* obj) {
    if (!cJSON_IsObject(obj)) return false;
    for (cJSON* a = obj->child; a; a = a->next) {
        if (!a->string) continue;
        for (cJSON* b = a->next; b; b = b->next) {
            if (b->string && strcmp(a->string, b->string) == 0)
                return true;
        }
    }
    return false;
}

static int cmp_strp(const void* a, const void* b) {
    return strcmp(*(const char* const*)a, *(const char* const*)b);
}

static bool dashboard_schema_ok(cJSON* root, const char** self_out,
                                double* ts_out, int* degrade_level_out,
                                int* degrade_timed_out_out,
                                int* degrade_node_count_out,
                                bool* degrade_consistent_out) {
    *degrade_level_out = -1;
    *degrade_timed_out_out = -1;
    *degrade_node_count_out = -1;
    *degrade_consistent_out = false;
    if (!cJSON_IsObject(root)) return false;
    if (json_object_has_duplicate_keys(root)) return false;
    if (cJSON_GetObjectItemCaseSensitive(root, "source") ||
        cJSON_GetObjectItemCaseSensitive(root, "stale") ||
        cJSON_GetObjectItemCaseSensitive(root, "age_sec")) return false;
    cJSON* topic = cJSON_GetObjectItemCaseSensitive(root, "topic");
    if (topic && (!cJSON_IsString(topic) ||
                  strcmp(topic->valuestring, DASHBOARD_BRIDGE_TOPIC) != 0))
        return false;
    cJSON* self = cJSON_GetObjectItemCaseSensitive(root, "self");
    cJSON* ts = cJSON_GetObjectItemCaseSensitive(root, "timestamp");
    cJSON* nodes = cJSON_GetObjectItemCaseSensitive(root, "nodes");
    cJSON* metrics = cJSON_GetObjectItemCaseSensitive(root, "metrics");
    if (!cJSON_IsString(self) || !self->valuestring[0] ||
        strlen(self->valuestring) >= 64) return false;
    if (!cJSON_IsNumber(ts) || !isfinite(ts->valuedouble) ||
        ts->valuedouble <= 0) return false;
    if (!cJSON_IsArray(nodes) || !cJSON_IsObject(metrics)) return false;
    if (json_object_has_duplicate_keys(metrics)) return false;
    /* degrade 快照供 readiness：带了就必须形状合法（level/
     * timed_out_count/node_count 为非负整数），畸形 degrade
     * 不许让 readiness 读到垃圾；没带/残缺则未知（-1），
     * readiness 按 degrade_unknown fail-closed（R3）。 */
    cJSON* degrade = cJSON_GetObjectItemCaseSensitive(metrics, "degrade");
    if (degrade) {
        if (!cJSON_IsObject(degrade) ||
            json_object_has_duplicate_keys(degrade)) return false;
        cJSON* level = cJSON_GetObjectItemCaseSensitive(degrade, "level");
        cJSON* timed_out =
            cJSON_GetObjectItemCaseSensitive(degrade, "timed_out_count");
        cJSON* node_count =
            cJSON_GetObjectItemCaseSensitive(degrade, "node_count");
        const cJSON* fields[3] = {level, timed_out, node_count};
        int* outs[3] = {degrade_level_out, degrade_timed_out_out,
                        degrade_node_count_out};
        for (int i = 0; i < 3; i++) {
            if (!fields[i]) continue;
            double v = fields[i]->valuedouble;
            if (!cJSON_IsNumber(fields[i]) || !isfinite(v) || v < 0 ||
                v > 100000 || v != (double)(int)v) return false;
            *outs[i] = (int)v;
        }
        /* 帧内对账（R4+R5）：三字段齐全时，degrade.nodes[]
         * 逐节点证据必须与汇总字段自洽——长度==node_count、
         * timed_out 为 true 的个数==timed_out_count、lost 必
         * timed_out、active（若带）与 level>0 一致；且身份
         * 认人（R5：此前只数个数，同名重复两条/无 name 条目/
         * 条目内重复键 timed_out 首末错位都能凑数 ready）——
         * 每条 name 必填非空、组内不重名、条目无重复键。
         * 生产者 monitor_node 恒同源导出；对不上说明帧被
         * 拼凑/截断/版本漂移，readiness 按
         * degrade_inconsistent 不 ready（帧仍接受展示）。
         * nodes 缺失/非数组/条目非对象/timed_out 非 bool
         * 同样不一致，不许只报汇总数换 ready。 */
        if (*degrade_level_out >= 0 && *degrade_timed_out_out >= 0 &&
            *degrade_node_count_out >= 0) {
            cJSON* dnodes =
                cJSON_GetObjectItemCaseSensitive(degrade, "nodes");
            cJSON* active =
                cJSON_GetObjectItemCaseSensitive(degrade, "active");
            bool ok = cJSON_IsArray(dnodes) &&
                      cJSON_GetArraySize(dnodes) ==
                          *degrade_node_count_out &&
                      (!active ||
                       (cJSON_IsBool(active) &&
                        cJSON_IsTrue(active) ==
                            (*degrade_level_out > 0)));
            int timed_out_seen = 0;
            if (ok) {
                /* 身份判重走排序 O(n log n)：node_count 上限
                 * 100000，O(n^2) 两两比对是 crafted 帧的
                 * CPU 放大面。 */
                const char** names = NULL;
                if (*degrade_node_count_out > 0) {
                    names = (const char**)malloc(
                        sizeof(*names) *
                        (size_t)*degrade_node_count_out);
                    if (!names) ok = false;
                }
                int name_count = 0;
                for (cJSON* e = dnodes->child; ok && e; e = e->next) {
                    cJSON* to = cJSON_IsObject(e)
                        ? cJSON_GetObjectItemCaseSensitive(e, "timed_out")
                        : NULL;
                    cJSON* lost = cJSON_IsObject(e)
                        ? cJSON_GetObjectItemCaseSensitive(e, "lost")
                        : NULL;
                    cJSON* nm = cJSON_IsObject(e)
                        ? cJSON_GetObjectItemCaseSensitive(e, "name")
                        : NULL;
                    cJSON* age = cJSON_IsObject(e)
                        ? cJSON_GetObjectItemCaseSensitive(e, "age_ms")
                        : NULL;
                    if (!to || !cJSON_IsBool(to) ||
                        (lost && !cJSON_IsBool(lost)) ||
                        (lost && cJSON_IsTrue(lost) &&
                         !cJSON_IsTrue(to)) ||
                        json_object_has_duplicate_keys(e) ||
                        !cJSON_IsString(nm) || !nm->valuestring[0] ||
                        strlen(nm->valuestring) >= 128 ||
                        (age && (!cJSON_IsNumber(age) ||
                                 !isfinite(age->valuedouble) ||
                                 age->valuedouble < 0))) {
                        ok = false;
                        break;
                    }
                    names[name_count++] = nm->valuestring;
                    if (cJSON_IsTrue(to)) timed_out_seen++;
                }
                if (ok && name_count > 1) {
                    qsort(names, (size_t)name_count, sizeof(*names),
                          cmp_strp);
                    for (int i = 1; i < name_count; i++)
                        if (strcmp(names[i - 1], names[i]) == 0) {
                            ok = false;
                            break;
                        }
                }
                free(names);
            }
            *degrade_consistent_out =
                ok && timed_out_seen == *degrade_timed_out_out;
        }
    }
    *self_out = self->valuestring;
    *ts_out = ts->valuedouble;
    return true;
}

void monitor_server_inject_dashboard_json(MonitorServer* ms,
                                          const char* json, size_t len) {
    if (!ms || !json || len == 0) return;

    /* 先验 JSON 再验 schema 再验生产者时间戳：任意合法 JSON、
     * 错 topic、空对象、旧回放都不许把 age 清零标 live
     * （审计 ⑦ 实锤 1；陈旧 SHM 合法 JSON 毒负载同理）。 */
    const char* parse_end = NULL;
    cJSON* probe = cJSON_ParseWithLengthOpts(json, len, &parse_end, 0);
    if (probe && parse_end) {
        /* 尾随垃圾不许混过：合法前缀 + 垃圾尾巴正是陈旧 SHM 形态。 */
        while (parse_end < json + len &&
               (*parse_end == ' ' || *parse_end == '\n' ||
                *parse_end == '\r' || *parse_end == '\t')) parse_end++;
        if (parse_end != json + len) {
            cJSON_Delete(probe);
            probe = NULL;
        }
    }
    if (!probe) {
        MonitorFreshnessStats st = fresh_snapshot(ms);
        if (!st.dashboard_rejected_non_json) {   /* 只吵一次，防刷屏 */
            fprintf(stderr, "[monitor_server] WARN: 拒收非 JSON dashboard 负载 "
                    "(%zu 字节) —— 通常是陈旧 IPC 共享内存段"
                    "（前一个进程崩溃/测试退出后残留）\n", len);
        }
        fresh_bump(ms, &ms->fresh_stats.dashboard_rejected_non_json);
        return;
    }
    const char* self = NULL;
    double producer_ts = 0;
    int degrade_level = -1, degrade_timed_out = -1, degrade_node_count = -1;
    bool degrade_consistent = false;
    if (!dashboard_schema_ok(probe, &self, &producer_ts, &degrade_level,
                             &degrade_timed_out, &degrade_node_count,
                             &degrade_consistent)) {
        cJSON_Delete(probe);
        fresh_bump(ms, &ms->fresh_stats.dashboard_rejected_schema);
        return;
    }
    char self_copy[64];
    snprintf(self_copy, sizeof(self_copy), "%s", self);
    cJSON_Delete(probe);

    double now_rt = (double)clock_now_realtime_us() / 1000000.0;
    double producer_age = now_rt - producer_ts;
    if (producer_age > ms->dashboard_stale_sec ||
        producer_age < -(double)MONITOR_PRODUCER_FUTURE_SKEW_SEC) {
        /* 生产时刻已老/未来偏斜过大：拒收，不刷新 live。 */
        fresh_bump(ms, &ms->fresh_stats.dashboard_rejected_stale_producer);
        return;
    }

    /* 先分配后替换：malloc 失败保留旧缓存且不更新 freshness
     * （审计实锤 5：旧实现 free 旧缓存后照常刷新时间戳）。 */
    char* copy = (char*)malloc(len + 1);
    if (!copy) {
        fresh_bump(ms, &ms->fresh_stats.dashboard_rejected_schema);
        return;
    }
    memcpy(copy, json, len);
    copy[len] = '\0';

    uint64_t now_mono_us = clock_now_monotonic_wall_us();
    uint64_t anchor_us = now_mono_us;
    if (producer_age > 0) {
        uint64_t age_us = (uint64_t)(producer_age * 1000000.0);
        anchor_us = now_mono_us > age_us ? now_mono_us - age_us : 0;
    }

    /* 有效生产者时刻钳到接收时刻：未来偏斜窗内的帧锚点记
     * now，乱序门也只记 now——否则一帧 now+1.9 会毒化后续
     * 真实帧长达 stale 窗（可靠性席实锤）。 */
    double effective_ts = producer_ts < now_rt ? producer_ts : now_rt;

    pthread_mutex_lock(&ms->cached_mutex);
    /* 乱序回放：全局 timestamp 单调（单槽单生产者权威），
     * 异 self 旧帧同样不许盖新帧把 age 拉回去。逃生口：
     * 上一帧已 stale（生产者重启/时钟回拨后恢复），允许
     * 重新锚定，不永久锁死。 */
    double last_age = ms->cached_json_time_us &&
                      now_mono_us > ms->cached_json_time_us
        ? (double)(now_mono_us - ms->cached_json_time_us) / 1000000.0 : 1e9;
    if (ms->cached_json && effective_ts < ms->last_producer_ts - 0.001 &&
        last_age <= ms->dashboard_stale_sec) {
        pthread_mutex_unlock(&ms->cached_mutex);
        free(copy);
        fresh_bump(ms, &ms->fresh_stats.dashboard_rejected_out_of_order);
        return;
    }
    free(ms->cached_json);
    ms->cached_json = copy;
    ms->cached_json_len = len;
    ms->cached_json_time_us = anchor_us;
    ms->cached_json_version++;
    snprintf(ms->last_dashboard_self, sizeof(ms->last_dashboard_self),
             "%s", self_copy);
    ms->last_producer_ts = effective_ts;
    ms->last_degrade_level = degrade_level;
    ms->last_degrade_timed_out = degrade_timed_out;
    ms->last_degrade_node_count = degrade_node_count;
    ms->last_degrade_consistent = degrade_consistent;
    pthread_cond_signal(&ms->cached_cond);  /* wake SSE handler */
    pthread_mutex_unlock(&ms->cached_mutex);

    pthread_mutex_lock(&ms->freshness_mutex);
    if (anchor_us > ms->last_dashboard_data_us)
        ms->last_dashboard_data_us = anchor_us;  /* activity 年龄只许单调 */
    ms->fresh_stats.dashboard_accepted++;
    pthread_mutex_unlock(&ms->freshness_mutex);
}

double monitor_server_dashboard_age_sec(MonitorServer* ms) {
    if (!ms) return 1e9;
    pthread_mutex_lock(&ms->freshness_mutex);
    uint64_t last = ms->last_dashboard_data_us;
    pthread_mutex_unlock(&ms->freshness_mutex);
    if (last == 0) return 1e9;  /* never received data */
    uint64_t now = clock_now_monotonic_wall_us();
    return now > last ? (double)(now - last) / 1000000.0 : 0.0;
}

double monitor_server_stats_age_sec(MonitorServer* ms) {
    if (!ms) return 1e9;
    pthread_mutex_lock(&ms->freshness_mutex);
    uint64_t last = ms->last_stats_data_us;
    pthread_mutex_unlock(&ms->freshness_mutex);
    if (last == 0) return 1e9;  /* never received data */
    uint64_t now = clock_now_monotonic_wall_us();
    return now > last ? (double)(now - last) / 1000000.0 : 0.0;
}

void monitor_server_set_ipc_health(MonitorServer* ms, uint64_t drop_count,
                                   uint64_t reconnect_count, bool degraded) {
    if (!ms) return;
    pthread_mutex_lock(&ms->freshness_mutex);
    ms->ipc_drop_count = drop_count;
    ms->ipc_reconnect_count = reconnect_count;
    ms->ipc_degraded = degraded;
    pthread_mutex_unlock(&ms->freshness_mutex);
}

void monitor_server_get_freshness_stats(MonitorServer* ms,
                                        MonitorFreshnessStats* out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (ms) *out = fresh_snapshot(ms);
}

bool monitor_server_is_ready(MonitorServer* ms, double* dashboard_age_sec) {
    ReadinessDetail d = readiness_snapshot(ms);
    if (dashboard_age_sec) *dashboard_age_sec = d.dashboard_age_sec;
    return d.ready;
}
