/**
 * test_bridges.c — 传输/可视化桥接栈单元测试
 *
 * 覆盖质量收敛阶段点名的三个模块（跨进程 topic bridge / IPC / 发现）：
 *   - transport.c        统一传输抽象（此处测 LOCAL 策略，进程内闭环）
 *   - stats_bridge.c     跨进程 topic 统计 IPC 桥接
 *   - dashboard_bridge.c 跨进程仪表盘 JSON IPC 桥接（含分块/重组协议）
 *
 * stats/dashboard 桥接原本用于跨进程，但同一进程内 publisher + subscriber
 * 打开同名 POSIX 共享内存通道即可端到端验证序列化/重组逻辑，无需 fork。
 *
 * 编译为 C，链接 flowengine_core，保持与核心库一致的 ABI。
 */

#include "transport.h"
#include "network_transport.h"
#include "stats_bridge.h"
#include "dashboard_bridge.h"
#include "message_bus.h"
#include "ipc_channel.h"
#include "error_codes.h"
#include "monitor_server.h"
#include "clock_service.h"
#include "shm_arena.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <unistd.h>
#include <pthread.h>
#if !defined(_WIN32)
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#endif

/* ── 测试宏（与 test_new_modules.c 保持一致风格）──────────── */

static int g_passed = 0;
static int g_failed = 0;

#define TEST(name) \
    do { printf("  %-50s ", name); fflush(stdout); } while (0)

#define PASS() \
    do { printf("\xE2\x9C\x85 PASS\n"); g_passed++; } while (0)

#define FAIL(fmt, ...) \
    do { printf("\xE2\x9D\x8C FAIL: " fmt "\n", ##__VA_ARGS__); g_failed++; } while (0)

#define ASSERT(cond, fmt, ...) \
    do { if (!(cond)) { FAIL(fmt, ##__VA_ARGS__); return; } } while (0)

/* ══════════════════════════════════════════════════════════ */
/* Transport (LOCAL policy)                                    */
/* ══════════════════════════════════════════════════════════ */

typedef struct {
    pthread_mutex_t m;
    int count;
    int last_val;
} LocalCounter;

static void local_counter_cb(const Message* msg, void* ud) {
    LocalCounter* c = (LocalCounter*)ud;
    int val = 0;
    if (msg->data_size >= sizeof(int)) memcpy(&val, msg->data, sizeof(int));
    pthread_mutex_lock(&c->m);
    c->count++;
    c->last_val = val;
    pthread_mutex_unlock(&c->m);
}

static void test_transport_local_create(void) {
    TEST("transport create/start/stop (LOCAL)");
    MessageBus* bus = message_bus_create("t_local");
    ASSERT(bus != NULL, "bus create failed");

    Transport* t = transport_create(bus, NULL, TRANSPORT_LOCAL);
    ASSERT(t != NULL, "transport create failed");

    ASSERT(transport_start(t) == 0, "transport start failed");
    transport_stop(t);

    transport_destroy(t);
    message_bus_destroy(bus);
    PASS();
}

static void test_transport_local_pubsub(void) {
    TEST("transport LOCAL publish/subscribe delivery");
    MessageBus* bus = message_bus_create("t_ps");
    ASSERT(bus != NULL, "bus create failed");
    Transport* t = transport_create(bus, NULL, TRANSPORT_LOCAL);
    ASSERT(t != NULL, "transport create failed");

    LocalCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0 };
    transport_advertise(t, "test/topic", 0);
    ASSERT(transport_subscribe(t, "test/topic", local_counter_cb, &c) == 0,
           "subscribe failed");

    int v = 42;
    ASSERT(transport_publish(t, "test/topic", &v, sizeof(v)) == 0,
           "publish failed");
    usleep(50000);  /* bus delivery is async */

    ASSERT(c.count == 1, "expected 1 delivery, got %d", c.count);
    ASSERT(c.last_val == 42, "expected payload 42, got %d", c.last_val);

    /* Route for a LOCAL-policy transport must be ROUTE_LOCAL */
    ASSERT(transport_route_type(t, "test/topic") == ROUTE_LOCAL,
           "expected ROUTE_LOCAL");

    transport_destroy(t);
    message_bus_destroy(bus);
    PASS();
}

static void test_transport_stats(void) {
    TEST("transport stats count local publishes");
    MessageBus* bus = message_bus_create("t_stats");
    ASSERT(bus != NULL, "bus create failed");
    Transport* t = transport_create(bus, NULL, TRANSPORT_LOCAL);
    ASSERT(t != NULL, "transport create failed");

    LocalCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0 };
    transport_subscribe(t, "test/count", local_counter_cb, &c);

    int v = 7;
    for (int i = 0; i < 3; i++) transport_publish(t, "test/count", &v, sizeof(v));
    usleep(50000);  /* bus delivery is async */

    TransportStats st;
    memset(&st, 0, sizeof(st));
    transport_get_stats(t, &st);
    ASSERT(st.local_published >= 3, "expected >=3 local_published, got %llu",
           (unsigned long long)st.local_published);
    ASSERT(c.count == 3, "expected 3 deliveries, got %d", c.count);

    transport_destroy(t);
    message_bus_destroy(bus);
    PASS();
}

static void test_transport_unsubscribe(void) {
    TEST("transport unsubscribe stops delivery");
    MessageBus* bus = message_bus_create("t_unsub");
    ASSERT(bus != NULL, "bus create failed");
    Transport* t = transport_create(bus, NULL, TRANSPORT_LOCAL);
    ASSERT(t != NULL, "transport create failed");

    LocalCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0 };
    transport_subscribe(t, "test/unsub", local_counter_cb, &c);

    int v = 1;
    transport_publish(t, "test/unsub", &v, sizeof(v));
    usleep(50000);  /* bus delivery is async */
    ASSERT(c.count == 1, "expected 1 before unsub, got %d", c.count);

    transport_unsubscribe(t, "test/unsub", local_counter_cb);
    transport_publish(t, "test/unsub", &v, sizeof(v));
    usleep(50000);
    ASSERT(c.count == 1, "expected still 1 after unsub, got %d", c.count);

    transport_destroy(t);
    message_bus_destroy(bus);
    PASS();
}

typedef struct {
    int delivered;
    uint64_t ipc_delivered;
} IpcQosResult;

typedef struct {
    pthread_mutex_t mutex;
    int count;
    int last_value;
} NetworkSink;

static void network_sink_cb(const Message* msg, void* user_data) {
    NetworkSink* sink = (NetworkSink*)user_data;
    int value = 0;
    if (msg->data_size >= sizeof(value)) memcpy(&value, msg->data, sizeof(value));
    pthread_mutex_lock(&sink->mutex);
    sink->count++;
    sink->last_value = value;
    pthread_mutex_unlock(&sink->mutex);
}

static void test_network_transport_roundtrip(void) {
    TEST("NetworkTransport TCP roundtrip");
    MessageBus* sender_bus = message_bus_create("t_net_sender");
    MessageBus* receiver_bus = message_bus_create("t_net_receiver");
    ASSERT(sender_bus != NULL && receiver_bus != NULL, "bus create failed");

    NetworkTransport* receiver =
        net_transport_create("127.0.0.1", 17771, receiver_bus, NULL);
    NetworkTransport* sender =
        net_transport_create("127.0.0.1", 17770, sender_bus, NULL);
    ASSERT(receiver != NULL && sender != NULL,
           "network transport create failed");

    NetworkSink sink = { PTHREAD_MUTEX_INITIALIZER, 0, 0 };
    ASSERT(message_bus_subscribe(receiver_bus, "test/network",
                                 network_sink_cb, &sink) == 0,
           "receiver subscribe failed");
    ASSERT(net_transport_bridge_topic(sender, "test/network") == 0,
           "sender bridge failed");
    ASSERT(net_transport_start(receiver) == 0, "receiver start failed");
    ASSERT(net_transport_start(sender) == 0, "sender start failed");
    ASSERT(net_transport_connect(sender, "127.0.0.1", 17771) == 0,
           "sender connect failed");

    int value = 1234;
    ASSERT(message_bus_publish(sender_bus, "test/network", "test",
                               &value, sizeof(value)) == 0,
           "sender publish failed");
    usleep(250000);

    pthread_mutex_lock(&sink.mutex);
    int count = sink.count;
    int last_value = sink.last_value;
    pthread_mutex_unlock(&sink.mutex);
    ASSERT(count == 1, "expected one network delivery, got %d", count);
    ASSERT(last_value == value, "expected %d, got %d", value, last_value);

    NetTransportStats tx = {0};
    net_transport_get_stats(sender, &tx);
    size_t expect = 4u + (size_t)NET_WIRE_HEADER_SIZE + sizeof(value);
    ASSERT(tx.msgs_sent == 1, "expected 1 sent msg, got %llu",
           (unsigned long long)tx.msgs_sent);
    ASSERT(tx.bytes_sent == expect,
           "compact wire expected %zu B, got bytes_sent=%llu (legacy full Message would be %zu)",
           expect, (unsigned long long)tx.bytes_sent, 4u + sizeof(Message));

    net_transport_destroy(sender);
    net_transport_destroy(receiver);
    message_bus_destroy(sender_bus);
    message_bus_destroy(receiver_bus);
    PASS();
}

#if !defined(_WIN32)
static int wait_network_sink(NetworkSink* sink, int target, int timeout_ms) {
    int spins = timeout_ms / 2;
    if (spins < 1) spins = 1;
    for (int i = 0; i < spins; i++) {
        pthread_mutex_lock(&sink->mutex);
        int count = sink->count;
        pthread_mutex_unlock(&sink->mutex);
        if (count >= target) return count;
        usleep(2000);
    }
    pthread_mutex_lock(&sink->mutex);
    int count = sink->count;
    pthread_mutex_unlock(&sink->mutex);
    return count;
}

static void test_network_transport_compact_burst(void) {
    TEST("NetworkTransport compact TCP burst");
    const int burst = 256;
    const uint16_t base_port = 18771;
    MessageBus* sender_bus = NULL;
    MessageBus* receiver_bus = NULL;
    NetworkTransport* sender = NULL;
    NetworkTransport* receiver = NULL;
    int started = 0;

    for (int attempt = 0; attempt < 8 && !started; attempt++) {
        uint16_t recv_port = (uint16_t)(base_port + (uint16_t)attempt * 2);
        uint16_t send_port = (uint16_t)(recv_port + 1);
        sender_bus = message_bus_create("t_net_burst_tx");
        receiver_bus = message_bus_create("t_net_burst_rx");
        ASSERT(sender_bus != NULL && receiver_bus != NULL, "bus create failed");
        receiver = net_transport_create("127.0.0.1", recv_port, receiver_bus, NULL);
        sender = net_transport_create("127.0.0.1", send_port, sender_bus, NULL);
        ASSERT(receiver != NULL && sender != NULL, "transport create failed");

        int connected = 0;
        if (net_transport_bridge_topic(sender, "test/burst") == 0 &&
            net_transport_start(receiver) == 0 &&
            net_transport_start(sender) == 0 &&
            net_transport_connect(sender, "127.0.0.1", recv_port) == 0) {
            for (int w = 0; w < 100; w++) {
                if (net_transport_connection_count(sender) >= 1 &&
                    net_transport_connection_count(receiver) >= 1) {
                    connected = 1;
                    break;
                }
                usleep(2000);
            }
        }
        if (!connected) {
            net_transport_destroy(sender);
            net_transport_destroy(receiver);
            message_bus_destroy(sender_bus);
            message_bus_destroy(receiver_bus);
            sender = receiver = NULL;
            sender_bus = receiver_bus = NULL;
            continue;
        }
        started = 1;
    }
    ASSERT(started, "failed to bind/connect loopback pair");

    NetworkSink sink = { PTHREAD_MUTEX_INITIALIZER, 0, 0 };
    ASSERT(message_bus_subscribe(receiver_bus, "test/burst",
                                 network_sink_cb, &sink) == 0,
           "receiver subscribe failed");

    for (int i = 0; i < burst; i++) {
        ASSERT(message_bus_publish(sender_bus, "test/burst", "test",
                                   &i, sizeof(i)) == 0,
               "publish failed at %d", i);
    }

    int count = wait_network_sink(&sink, burst, 2000);
    ASSERT(count == burst,
           "expected %d deliveries within 2s, got %d (old 64KB/10ms recv cannot)",
           burst, count);

    NetTransportStats tx = {0};
    net_transport_get_stats(sender, &tx);
    size_t expect = (4u + (size_t)NET_WIRE_HEADER_SIZE + sizeof(int)) * (size_t)burst;
    ASSERT(tx.msgs_sent == (uint64_t)burst, "expected %d sent, got %llu",
           burst, (unsigned long long)tx.msgs_sent);
    ASSERT(tx.bytes_sent == expect,
           "compact burst wire expected %zu B, got %llu",
           expect, (unsigned long long)tx.bytes_sent);

    net_transport_destroy(sender);
    net_transport_destroy(receiver);
    message_bus_destroy(sender_bus);
    message_bus_destroy(receiver_bus);
    PASS();
}
#endif

#if !defined(_WIN32)
static void test_transport_ipc_qos_depth(void) {
    TEST("transport IPC uses publisher topic QoS depth");

    int start_pipe[2];
    int result_pipe[2];
    ASSERT(pipe(start_pipe) == 0, "start pipe failed");
    ASSERT(pipe(result_pipe) == 0, "result pipe failed");

    pid_t pid = fork();
    ASSERT(pid >= 0, "fork failed");
    if (pid == 0) {
        close(start_pipe[1]);
        close(result_pipe[0]);

        char start = 0;
        if (read(start_pipe[0], &start, sizeof(start)) != sizeof(start))
            _exit(2);
        close(start_pipe[0]);

        IpcQosResult result = {0};
        MessageBus* bus = message_bus_create("ipc_qos_sub");
        Transport* t = bus ? transport_create(bus, NULL, TRANSPORT_IPC) : NULL;
        LocalCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0 };
        if (t && transport_subscribe(t, "test/ipc_qos_depth",
                                     local_counter_cb, &c) == 0) {
            usleep(200000);
            TransportStats stats;
            transport_get_stats(t, &stats);
            pthread_mutex_lock(&c.m);
            result.delivered = c.count;
            pthread_mutex_unlock(&c.m);
            result.ipc_delivered = stats.ipc_delivered;
        }

        if (t) transport_destroy(t);
        if (bus) message_bus_destroy(bus);
        if (write(result_pipe[1], &result, sizeof(result)) != sizeof(result))
            _exit(3);
        close(result_pipe[1]);
        _exit(0);
    }

    close(start_pipe[0]);
    close(result_pipe[1]);

    MessageBus* bus = message_bus_create("ipc_qos_pub");
    ASSERT(bus != NULL, "publisher bus create failed");
    Transport* t = transport_create(bus, NULL, TRANSPORT_IPC);
    ASSERT(t != NULL, "publisher transport create failed");

    TopicQos qos = {
        .reliability = QOS_BEST_EFFORT,
        .depth = 3,
        .policy = QOS_DROP_OLDEST,
        .transport = TRANSPORT_SHM,
    };
    ASSERT(message_bus_set_topic_qos(bus, "test/ipc_qos_depth", &qos) == 0,
           "set topic QoS failed");
    ASSERT(transport_advertise(t, "test/ipc_qos_depth", 0) == 0,
           "advertise failed");

    for (int i = 0; i < 8; i++)
        ASSERT(transport_publish(t, "test/ipc_qos_depth", &i, sizeof(i)) == 0,
               "publish %d failed", i);

    TransportStats publisher_stats;
    transport_get_stats(t, &publisher_stats);
    ASSERT(publisher_stats.ipc_published == 8,
           "expected 8 IPC publishes, got %llu",
           (unsigned long long)publisher_stats.ipc_published);

    char start = 1;
    ASSERT(write(start_pipe[1], &start, sizeof(start)) == sizeof(start),
           "failed to release subscriber");
    close(start_pipe[1]);

    IpcQosResult result = {0};
    ssize_t received = read(result_pipe[0], &result, sizeof(result));
    close(result_pipe[0]);
    int status = 0;
    ASSERT(waitpid(pid, &status, 0) == pid, "waitpid failed");

    transport_destroy(t);
    message_bus_destroy(bus);

    ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
           "subscriber exited abnormally (status=%d)", status);
    ASSERT(received == (ssize_t)sizeof(result), "subscriber result missing");
    ASSERT(result.delivered == 3,
           "expected 3 retained QoS-depth messages, got %d", result.delivered);
    ASSERT(result.ipc_delivered == 3,
           "expected 3 observable IPC deliveries, got %llu",
           (unsigned long long)result.ipc_delivered);
    PASS();
}
#endif

/* ══════════════════════════════════════════════════════════ */
/* stats_bridge                                                */
/* ══════════════════════════════════════════════════════════ */

typedef struct {
    pthread_mutex_t m;
    int received;
    StatsPacket last;
} StatsSink;

static void stats_sink_cb(const Message* msg, void* ud);

static IpcChannel* open_stats_subscriber_retry(StatsSink* s) {
    for (int i = 0; i < 20; i++) {
        IpcChannel* sub = stats_bridge_subscriber_open(stats_sink_cb, s);
        if (sub) return sub;
        usleep(50000);
    }
    return NULL;
}

static void stats_sink_cb(const Message* msg, void* ud) {
    StatsSink* s = (StatsSink*)ud;
    if (msg->data_size < sizeof(StatsPacket)) return;
    pthread_mutex_lock(&s->m);
    s->received++;
    memcpy(&s->last, msg->data, sizeof(StatsPacket));
    pthread_mutex_unlock(&s->m);
}

static void test_stats_bridge_open(void) {
    TEST("stats_bridge publisher/subscriber open");
    IpcChannel* pub = stats_bridge_publisher_open();
    ASSERT(pub != NULL, "publisher open failed");

    StatsSink s;
    memset(&s, 0, sizeof(s));
    pthread_mutex_init(&s.m, NULL);
    IpcChannel* sub = open_stats_subscriber_retry(&s);
    ASSERT(sub != NULL, "subscriber open failed (publisher must exist first)");

    ipc_channel_close(sub);
    ipc_channel_close(pub);
    PASS();
}

static void test_stats_bridge_roundtrip(void) {
    TEST("stats_bridge serialize/deliver bus stats");
    IpcChannel* pub = stats_bridge_publisher_open();
    ASSERT(pub != NULL, "publisher open failed");

    StatsSink s;
    memset(&s, 0, sizeof(s));
    pthread_mutex_init(&s.m, NULL);
    IpcChannel* sub = open_stats_subscriber_retry(&s);
    ASSERT(sub != NULL, "subscriber open failed");
    ipc_channel_start(sub);
    usleep(50000);

    /* Generate some real bus traffic so stats are non-empty */
    MessageBus* bus = message_bus_create("t_statsbus");
    ASSERT(bus != NULL, "bus create failed");
    LocalCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0 };
    message_bus_subscribe(bus, "sensor/lidar", local_counter_cb, &c);
    int v = 5;
    for (int i = 0; i < 4; i++)
        message_bus_publish(bus, "sensor/lidar", "test", &v, sizeof(v));

    ASSERT(stats_bridge_publish(pub, bus, "unit_test") == 0,
           "stats_bridge_publish failed");
    usleep(150000);

    ipc_channel_stop(sub);

    pthread_mutex_lock(&s.m);
    int got = s.received;
    StatsPacket pkt = s.last;
    pthread_mutex_unlock(&s.m);

    ASSERT(got == 1, "expected 1 stats packet, got %d", got);
    ASSERT(strcmp(pkt.source_name, "unit_test") == 0,
           "expected source 'unit_test', got '%s'", pkt.source_name);
    ASSERT(pkt.topic_count >= 1, "expected >=1 topic, got %u", pkt.topic_count);

    int found = 0;
    for (uint32_t i = 0; i < pkt.topic_count; i++) {
        if (strcmp(pkt.topics[i].topic, "sensor/lidar") == 0) {
            found = 1;
            ASSERT(pkt.topics[i].publish_count >= 4,
                   "expected >=4 publishes, got %llu",
                   (unsigned long long)pkt.topics[i].publish_count);
        }
    }
    ASSERT(found, "sensor/lidar topic missing from packet");

    message_bus_destroy(bus);
    ipc_channel_close(sub);
    ipc_channel_close(pub);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* dashboard_bridge                                            */
/* ══════════════════════════════════════════════════════════ */

typedef struct {
    pthread_mutex_t m;
    int   received;
    char* last;
    size_t last_len;
} JsonSink;

static void json_sink_cb(const char* json, size_t len, void* ud);

static IpcChannel* open_dashboard_subscriber_retry(JsonSink* s) {
    for (int i = 0; i < 20; i++) {
        IpcChannel* sub = dashboard_bridge_subscriber_open(json_sink_cb, s);
        if (sub) return sub;
        usleep(50000);
    }
    return NULL;
}

static void json_sink_cb(const char* json, size_t len, void* ud) {
    JsonSink* s = (JsonSink*)ud;
    pthread_mutex_lock(&s->m);
    s->received++;
    free(s->last);
    s->last = (char*)malloc(len + 1);
    if (s->last) {
        memcpy(s->last, json, len);
        s->last[len] = '\0';
    }
    s->last_len = len;
    pthread_mutex_unlock(&s->m);
}

static void test_dashboard_bridge_single_chunk(void) {
    TEST("dashboard_bridge single-chunk roundtrip");
    IpcChannel* pub = dashboard_bridge_publisher_open();
    ASSERT(pub != NULL, "publisher open failed");

    JsonSink s;
    memset(&s, 0, sizeof(s));
    pthread_mutex_init(&s.m, NULL);
    IpcChannel* sub = open_dashboard_subscriber_retry(&s);
    ASSERT(sub != NULL, "subscriber open failed");
    ipc_channel_start(sub);
    usleep(50000);

    const char* json = "{\"vehicle\":{\"x\":1.5,\"y\":2.0},\"ok\":true}";
    ASSERT(dashboard_bridge_publish(pub, json, strlen(json)) == 0,
           "publish failed");
    /* Poll instead of assuming the receiver thread runs within 150ms: under
     * `ctest -j` scheduling this test occasionally saw 0 snapshots. */
    for (int i = 0; i < 200; i++) {
        pthread_mutex_lock(&s.m);
        int got_now = s.received;
        pthread_mutex_unlock(&s.m);
        if (got_now >= 1) break;
        usleep(10000);
    }

    ipc_channel_stop(sub);

    pthread_mutex_lock(&s.m);
    int got = s.received;
    int match = (s.last && strcmp(s.last, json) == 0);
    pthread_mutex_unlock(&s.m);

    ASSERT(got == 1, "expected 1 snapshot, got %d", got);
    ASSERT(match, "reassembled JSON mismatch: '%s'", s.last ? s.last : "(null)");

    free(s.last);
    dashboard_bridge_subscriber_close(sub);
    ipc_channel_close(pub);
    PASS();
}

static void test_dashboard_bridge_multi_chunk(void) {
    TEST("dashboard_bridge multi-chunk reassembly");
    IpcChannel* pub = dashboard_bridge_publisher_open();
    ASSERT(pub != NULL, "publisher open failed");

    JsonSink s;
    memset(&s, 0, sizeof(s));
    pthread_mutex_init(&s.m, NULL);
    IpcChannel* sub = open_dashboard_subscriber_retry(&s);
    ASSERT(sub != NULL, "subscriber open failed");
    ipc_channel_start(sub);
    usleep(50000);

    /* Build a JSON payload larger than the legacy 4096 stack buffer to
     * exercise the single-chunk path with a large payload.
     * DASHBOARD_CHUNK_DATA_SIZE = MSG_BUS_MAX_DATA_SIZE - 12 = 65524,
     * so 10000 bytes → single chunk, but > 4096 → catches stack truncation. */
    const size_t big_len = 10000;
    char* big = (char*)malloc(big_len + 1);
    ASSERT(big != NULL, "alloc failed");
    for (size_t i = 0; i < big_len; i++) {
        /* printable, non-zero ASCII so the reassembler's length probe works */
        big[i] = (char)('A' + (int)(i % 26));
    }
    big[big_len] = '\0';

    ASSERT(dashboard_bridge_publish(pub, big, big_len) == 0, "publish failed");
    usleep(250000);

    ipc_channel_stop(sub);

    pthread_mutex_lock(&s.m);
    int got = s.received;
    size_t got_len = s.last_len;
    int match = (s.last && s.last_len == big_len && memcmp(s.last, big, big_len) == 0);
    pthread_mutex_unlock(&s.m);

    ASSERT(got == 1, "expected 1 snapshot, got %d", got);
    ASSERT(got_len == big_len, "expected len %zu, got %zu", big_len, got_len);
    ASSERT(match, "reassembled multi-chunk JSON mismatch");

    free(big);
    free(s.last);
    dashboard_bridge_subscriber_close(sub);
    ipc_channel_close(pub);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* ipc_channel 陈旧段 / 新鲜度契约                              */
/*                                                             */
/* 守的不变量：发布进程退出/崩溃/关闭后残留在 /dev/shm 的段，  */
/* 以及环里超过 IPC_CHANNEL_MAX_MESSAGE_AGE_SEC 的旧消息，      */
/* 都不得被新订阅者回放成 live 数据（monitor_http_integrity     */
/* 基线失败的机制层回归：70KB 合法 JSON 残留段曾被 flowmond     */
/* 标 stale:false, age_sec:0.0 下发）。活数据路径必须照常通。   */
/* ══════════════════════════════════════════════════════════ */

static void stale_test_channel_name(char* buf, size_t cap, const char* tag) {
    snprintf(buf, cap, "test_stale_%s_%ld", tag, (long)getpid());
}

#if !defined(_WIN32)
static void stale_test_unlink(const char* channel) {
    char name[160];
    snprintf(name, sizeof(name), "/%s_shm", channel);
    shm_unlink(name);
    snprintf(name, sizeof(name), "/flow_ipc_arena_%s", channel);
    shm_unlink(name);
}

static void test_ipc_dead_publisher_segment_rejected(void) {
    TEST("ipc stale segment: dead publisher rejected");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "dead");
    stale_test_unlink(channel);

    pid_t pid = fork();
    ASSERT(pid >= 0, "fork failed");
    if (pid == 0) {
        /* 崩溃模型：建段、发布、直接 _exit，不 close 不清理。 */
        IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
        if (!pub) _exit(2);
        int v = 42;
        if (ipc_channel_publish(pub, "t/stale", "dead_pub", &v, sizeof(v)) != 0)
            _exit(3);
        _exit(0);
    }
    int status = 0;
    ASSERT(waitpid(pid, &status, 0) == pid, "waitpid failed");
    ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
           "publisher child failed: status=%d", status);

    /* 发布者已死：残留段必须被拒绝，而不是回放那条 42。 */
    IpcChannel* sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
    if (sub) ipc_channel_close(sub);
    stale_test_unlink(channel);
    ASSERT(sub == NULL, "stale segment from dead publisher was accepted");
    PASS();
}

static void test_ipc_foreign_segment_rejected(void) {
    TEST("ipc stale segment: foreign segment rejected");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "foreign");
    stale_test_unlink(channel);

    /* 外来段：同名 shm 里填满垃圾（无 magic/version/epoch）。 */
    char shm_name[128];
    snprintf(shm_name, sizeof(shm_name), "/%s_shm", channel);
    int fd = shm_open(shm_name, O_CREAT | O_RDWR, 0600);
    ASSERT(fd >= 0, "shm_open failed");
    /* Segment size derived from the slot structure, not a magic
     * constant that rots when Message/header layout changes. */
    const size_t seg_size = 4096 + 8 * (sizeof(Message) + sizeof(uint64_t));
    ASSERT(ftruncate(fd, (off_t)seg_size) == 0, "ftruncate failed");
    void* p = mmap(NULL, seg_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ASSERT(p != MAP_FAILED, "mmap failed");
    memset(p, 0xFF, seg_size);
    munmap(p, seg_size);
    close(fd);

    IpcChannel* sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
    if (sub) ipc_channel_close(sub);
    stale_test_unlink(channel);
    ASSERT(sub == NULL, "foreign segment was accepted");
    PASS();
}
#endif /* !_WIN32 */

static void test_ipc_closed_segment_rejected_live_path_ok(void) {
    TEST("ipc stale segment: closed rejected, live ok");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "closed");
#if !defined(_WIN32)
    stale_test_unlink(channel);
#endif
    IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "publisher open failed");
    IpcChannel* sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
    ASSERT(sub != NULL, "subscriber open on live segment failed");

    LocalCounter c;
    memset(&c, 0, sizeof(c));
    pthread_mutex_init(&c.m, NULL);
    ASSERT(ipc_channel_subscribe(sub, local_counter_cb, &c) == 0,
           "subscribe failed");
    int v = 7;
    ASSERT(ipc_channel_publish(pub, "t/live", "pub", &v, sizeof(v)) == 0,
           "publish failed");
    ASSERT(ipc_channel_recv_once(sub, 1000) == 0, "live recv failed");
    pthread_mutex_lock(&c.m);
    int count = c.count, last = c.last_val;
    pthread_mutex_unlock(&c.m);
    ASSERT(count == 1 && last == 7, "live payload mismatch count=%d last=%d",
           count, last);

    ipc_channel_close(sub);
    ipc_channel_close(pub);

    /* 发布端已显式关闭（进程还活着）：新订阅者必须被拒绝。 */
    IpcChannel* sub2 = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
    if (sub2) ipc_channel_close(sub2);
#if !defined(_WIN32)
    stale_test_unlink(channel);
#endif
    ASSERT(sub2 == NULL, "closed segment was accepted by new subscriber");
    PASS();
}

static void test_ipc_stale_message_not_delivered(void) {
    TEST("ipc freshness: aged message skipped, fresh ok");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "fresh");
#if !defined(_WIN32)
    stale_test_unlink(channel);
#endif
    IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "publisher open failed");
    IpcChannel* sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
    ASSERT(sub != NULL, "subscriber open failed");

    LocalCounter c;
    memset(&c, 0, sizeof(c));
    pthread_mutex_init(&c.m, NULL);
    ASSERT(ipc_channel_subscribe(sub, local_counter_cb, &c) == 0,
           "subscribe failed");

    /* 发布者活着但停发：消息在环里老化超过契约上限后，
     * 迟读不得把它当新数据投递（挂死发布者的回放防护）。 */
    int old_v = 1;
    ASSERT(ipc_channel_publish(pub, "t/fresh", "pub", &old_v,
                               sizeof(old_v)) == 0, "publish old failed");
    sleep(IPC_CHANNEL_MAX_MESSAGE_AGE_SEC + 1);
    int rc = ipc_channel_recv_once(sub, 300);
    pthread_mutex_lock(&c.m);
    int count_after_stale = c.count;
    pthread_mutex_unlock(&c.m);
    ASSERT(rc != 0 && count_after_stale == 0,
           "aged message delivered as live (rc=%d count=%d)",
           rc, count_after_stale);
    ASSERT(ipc_channel_get_drop_count(sub) >= 1,
           "aged message not counted as dropped");

    int new_v = 2;
    ASSERT(ipc_channel_publish(pub, "t/fresh", "pub", &new_v,
                               sizeof(new_v)) == 0, "publish fresh failed");
    ASSERT(ipc_channel_recv_once(sub, 1000) == 0, "fresh recv failed");
    pthread_mutex_lock(&c.m);
    int count = c.count, last = c.last_val;
    pthread_mutex_unlock(&c.m);
    ASSERT(count == 1 && last == 2, "fresh payload mismatch count=%d last=%d",
           count, last);

    ipc_channel_close(sub);
    ipc_channel_close(pub);
#if !defined(_WIN32)
    stale_test_unlink(channel);
#endif
    PASS();
}


/* ── R2 must-fix regressions ─────────────────────────────── */

static void test_ipc_freshness_future_timestamp(void) {
    TEST("ipc freshness: future timestamp gate (no underflow)");
    uint64_t now = 100000000ULL;
    ASSERT(!ipc_channel_message_is_fresh(0, now), "zero ts fresh");
    ASSERT(ipc_channel_message_is_fresh(now, now), "now ts not fresh");
    ASSERT(ipc_channel_message_is_fresh(now + 500000ULL, now),
           "within-skew future ts not fresh");
    ASSERT(!ipc_channel_message_is_fresh(now + 2000000ULL, now),
           "far-future ts fresh");
    ASSERT(!ipc_channel_message_is_fresh(UINT64_MAX - 10, now),
           "overflow future ts fresh");
    ASSERT(!ipc_channel_message_is_fresh(now - 6000000ULL, now),
           "aged ts fresh");
    PASS();
}

static void test_ipc_single_publisher_refused(void) {
    TEST("ipc single publisher: second live publisher refused");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "single");
#if !defined(_WIN32)
    stale_test_unlink(channel);
#endif
    IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "first publisher open failed");
    IpcChannel* pub2 = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    if (pub2) ipc_channel_close(pub2);
    ASSERT(pub2 == NULL, "second live publisher was accepted (split-brain)");
    /* First publisher still works after the refusal. */
    IpcChannel* sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
    ASSERT(sub != NULL, "subscriber open failed");
    LocalCounter c; memset(&c, 0, sizeof(c));
    pthread_mutex_init(&c.m, NULL);
    ipc_channel_subscribe(sub, local_counter_cb, &c);
    int v = 11;
    ASSERT(ipc_channel_publish(pub, "t/single", "pub", &v, sizeof(v)) == 0,
           "publish after refusal failed");
    ASSERT(ipc_channel_recv_once(sub, 1000) == 0, "recv after refusal failed");
    ipc_channel_close(sub);
    ipc_channel_close(pub);
#if !defined(_WIN32)
    stale_test_unlink(channel);
#endif
    PASS();
}

#if !defined(_WIN32)
static void test_ipc_zombie_owner_rejected(void) {
    TEST("ipc stale segment: zombie owner rejected");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "zombie");
    stale_test_unlink(channel);
    pid_t pid = fork();
    ASSERT(pid >= 0, "fork failed");
    if (pid == 0) {
        IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
        if (!pub) _exit(2);
        int v = 42;
        ipc_channel_publish(pub, "t/zombie", "zombie_pub", &v, sizeof(v));
        _exit(0);  /* parent deliberately does not wait: zombie */
    }
    /* Wait until the child is a zombie (kill(pid,0) still succeeds). */
    int zombie = 0;
    for (int i = 0; i < 100 && !zombie; i++) {
        char path[64], buf[512];
        snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
        FILE* f = fopen(path, "r");
        if (f) {
            size_t n = fread(buf, 1, sizeof(buf) - 1, f);
            fclose(f);
            buf[n] = '\0';
            char* rp = strrchr(buf, ')');
            if (rp && rp[1] == ' ' && rp[2] == 'Z') zombie = 1;
        }
        if (!zombie) usleep(20000);
    }
    ASSERT(zombie, "child did not become zombie");
    IpcChannel* sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
    if (sub) ipc_channel_close(sub);
    int status = 0;
    waitpid(pid, &status, 0);
    stale_test_unlink(channel);
    ASSERT(sub == NULL, "segment with zombie owner was accepted");
    PASS();
}

static void test_ipc_pid_reuse_starttime_mismatch(void) {
    TEST("ipc stale segment: pid-reuse starttime mismatch rejected");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "reuse");
    stale_test_unlink(channel);
    pid_t pid = fork();
    ASSERT(pid >= 0, "fork failed");
    if (pid == 0) {
        IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
        if (!pub) _exit(2);
        int v = 1;
        ipc_channel_publish(pub, "t/reuse", "pub", &v, sizeof(v));
        sleep(10);
        _exit(0);
    }
    /* Wait for the segment, then tamper owner_start_ticks in the raw
     * mapping to simulate the pid having been recycled by a process
     * with a different start time. The qword equal to the child's
     * /proc starttime inside the (mostly zero) segment is the field. */
    char shm_name[128];
    snprintf(shm_name, sizeof(shm_name), "/%s_shm", channel);
    int fd = -1;
    for (int i = 0; i < 100 && fd < 0; i++) {
        fd = shm_open(shm_name, O_RDWR, 0600);
        if (fd < 0) usleep(20000);
    }
    ASSERT(fd >= 0, "segment never appeared");
    struct stat st;
    ASSERT(fstat(fd, &st) == 0, "fstat failed");
    void* p = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
    ASSERT(p != MAP_FAILED, "mmap failed");
    /* Child starttime from /proc. */
    char path[64], buf[1024];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    FILE* f = fopen(path, "r");
    ASSERT(f != NULL, "proc stat open failed");
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f); buf[n] = '\0';
    char* rp = strrchr(buf, ')');
    ASSERT(rp != NULL, "proc stat parse failed");
    char* save = NULL;
    char* tok = strtok_r(rp + 2, " ", &save);
    uint64_t start = 0;
    for (int field = 4; field <= 22 && tok; field++) {
        tok = strtok_r(NULL, " ", &save);
        if (field == 22 && tok) start = strtoull(tok, NULL, 10);
    }
    ASSERT(start != 0, "starttime parse failed");
    uint64_t* qwords = (uint64_t*)p;
    size_t nq = (size_t)st.st_size / sizeof(uint64_t);
    int tampered = 0;
    for (size_t i = 0; i < nq && !tampered; i++) {
        if (qwords[i] == start) { qwords[i] = start + 1; tampered = 1; }
    }
    munmap(p, (size_t)st.st_size);
    close(fd);
    ASSERT(tampered, "owner_start_ticks not found in segment");
    IpcChannel* sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
    if (sub) ipc_channel_close(sub);
    kill(pid, SIGKILL);
    int status = 0;
    waitpid(pid, &status, 0);
    stale_test_unlink(channel);
    ASSERT(sub == NULL, "pid-reuse segment was accepted");
    PASS();
}

static void test_ipc_publisher_restart_subscriber_heals(void) {
    TEST("ipc restart: open subscriber heals to new publisher");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "restart");
    stale_test_unlink(channel);

    pid_t pid1 = fork();
    ASSERT(pid1 >= 0, "fork1 failed");
    if (pid1 == 0) {
        IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
        if (!pub) _exit(2);
        int v = 1;
        ipc_channel_publish(pub, "t/restart", "pub1", &v, sizeof(v));
        sleep(10);
        _exit(0);
    }
    IpcChannel* sub = NULL;
    for (int i = 0; i < 50 && !sub; i++) {
        sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
        if (!sub) usleep(100000);
    }
    ASSERT(sub != NULL, "subscriber open failed");
    LocalCounter c; memset(&c, 0, sizeof(c));
    pthread_mutex_init(&c.m, NULL);
    ipc_channel_subscribe(sub, local_counter_cb, &c);
    ASSERT(ipc_channel_start(sub) == 0, "subscriber start failed");
    for (int i = 0; i < 50; i++) {
        pthread_mutex_lock(&c.m); int cnt = c.count; pthread_mutex_unlock(&c.m);
        if (cnt >= 1) break;
        usleep(100000);
    }
    pthread_mutex_lock(&c.m); int cnt1 = c.count; pthread_mutex_unlock(&c.m);
    ASSERT(cnt1 >= 1, "first publisher message not received");

    /* Publisher dies (crash model: SIGKILL, no close). */
    kill(pid1, SIGKILL);
    int status = 0;
    waitpid(pid1, &status, 0);
    usleep(300000);
    IpcChannelHealth health;
    ASSERT(ipc_channel_get_health(sub, &health) == 0, "health failed");
    ASSERT(health.degraded, "dead publisher not marked degraded");

    /* New publisher incarnation on the same channel name. */
    pid_t pid2 = fork();
    ASSERT(pid2 >= 0, "fork2 failed");
    if (pid2 == 0) {
        IpcChannel* pub = NULL;
        for (int i = 0; i < 50 && !pub; i++) {
            pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
            if (!pub) usleep(100000);
        }
        if (!pub) _exit(2);
        for (int i = 0; i < 100; i++) {
            int v = 2;
            ipc_channel_publish(pub, "t/restart", "pub2", &v, sizeof(v));
            usleep(200000);
        }
        _exit(0);
    }
    int healed = 0;
    for (int i = 0; i < 80 && !healed; i++) {
        pthread_mutex_lock(&c.m);
        healed = (c.count > cnt1 && c.last_val == 2);
        pthread_mutex_unlock(&c.m);
        if (!healed) usleep(100000);
    }
    ASSERT(ipc_channel_get_health(sub, &health) == 0, "health2 failed");
    ipc_channel_stop(sub);
    ipc_channel_close(sub);
    kill(pid2, SIGKILL);
    waitpid(pid2, &status, 0);
    stale_test_unlink(channel);
    ASSERT(healed, "subscriber did not heal to restarted publisher");
    ASSERT(health.reconnect_count >= 1, "reconnect not counted");
    ASSERT(!health.degraded, "still degraded after heal");
    PASS();
}

static void test_shm_arena_epoch_binding(void) {
    TEST("shm arena: epoch binding rejects other generation");
    char name[96];
    snprintf(name, sizeof(name), "test_arena_epoch_%ld", (long)getpid());
    ShmArena* w = shm_arena_create_epoch(name, 2u, 65536, 111);
    ASSERT(w != NULL, "arena create failed");
    ShmArena* wrong = shm_arena_open_epoch(name, 222);
    if (wrong) shm_arena_destroy(wrong, false);
    ASSERT(wrong == NULL, "arena opened with wrong epoch");
    ShmArena* right = shm_arena_open_epoch(name, 111);
    ASSERT(right != NULL, "arena open with right epoch failed");
    ASSERT(shm_arena_epoch(right) == 111, "arena epoch mismatch");
    shm_arena_destroy(right, false);
    shm_arena_destroy(w, true);
    PASS();
}
#endif /* !_WIN32 */

static void test_monitor_freshness_wall_clock(void) {
    TEST("monitor freshness: sim clock frozen, age still grows");
    MessageBus* bus = message_bus_create("t_monitor_clock");
    ASSERT(bus != NULL, "bus create failed");
    MonitorServer* ms = monitor_server_create(bus, NULL, 18991, NULL);
    ASSERT(ms != NULL, "monitor create failed");
    char json[256];
    snprintf(json, sizeof(json),
             "{\"self\":\"flow_launcher\",\"timestamp\":%.3f,"
             "\"nodes\":[],\"metrics\":{}}",
             (double)clock_now_realtime_us() / 1000000.0);
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    /* Freeze the simulation clock far in the past: freshness must
     * follow the monotonic wall clock, not sim time (R2 H2). */
    clock_set_sim_mode(true);
    clock_set_sim_time(1000000ULL);
    usleep(1200000);
    double age = monitor_server_dashboard_age_sec(ms);
    clock_set_sim_mode(false);
    monitor_server_destroy(ms);
    message_bus_destroy(bus);
    ASSERT(age >= 1.0, "dashboard age frozen by sim clock: %.3f", age);
    ASSERT(age < 10.0, "dashboard age implausible: %.3f", age);
    PASS();
}


static void make_dashboard_json(char* buf, size_t sz, double ts_offset_sec) {
    /* R3/R4：readiness 要求 degrade 三字段齐全、node_count>0
     * 且帧内对账一致（degrade.nodes[] 长度/计数与汇总对齐），
     * 标准新鲜帧带完整一致 degrade；未知/矛盾形态单独测。 */
    snprintf(buf, sz,
             "{\"self\":\"flow_launcher\",\"timestamp\":%.3f,"
             "\"nodes\":[],\"metrics\":{\"degrade\":{\"level\":0,"
             "\"active\":false,\"timed_out_count\":0,\"node_count\":1,"
             "\"nodes\":[{\"name\":\"n1\",\"timed_out\":false,"
             "\"lost\":false}]}}}",
             (double)clock_now_realtime_us() / 1000000.0 + ts_offset_sec);
}

static void test_monitor_inject_schema_and_producer_ts(void) {
    TEST("monitor inject: schema/old/wrong-topic rejected");
    MessageBus* bus = message_bus_create("t_monitor_schema");
    ASSERT(bus != NULL, "bus create failed");
    MonitorServer* ms = monitor_server_create(bus, NULL, 18992, NULL);
    ASSERT(ms != NULL, "monitor create failed");
    char json[512];
    const char* bad[] = {
        "{}",
        "{\"head\":\"arbitrary legal json\"}",
        "{\"self\":\"flow_launcher\",\"timestamp\":9999999999,"
        "\"nodes\":[],\"metrics\":{},\"topic\":\"wrong_topic\"}",
        "{\"self\":\"flow_launcher\",\"timestamp\":9999999999,"
        "\"nodes\":[],\"metrics\":{},\"source\":\"live\",\"stale\":false}",
        "{\"self\":\"flow_launcher\",\"nodes\":[],\"metrics\":{}}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        monitor_server_inject_dashboard_json(ms, bad[i], strlen(bad[i]));
    make_dashboard_json(json, sizeof(json), -3600.0);  /* 旧回放 */
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    make_dashboard_json(json, sizeof(json), 3600.0);   /* 未来伪造 */
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    MonitorFreshnessStats st;
    monitor_server_get_freshness_stats(ms, &st);
    ASSERT(st.dashboard_accepted == 0, "bad payload accepted");
    ASSERT(st.dashboard_rejected_schema >= 5,
           "schema rejects=%lu", (unsigned long)st.dashboard_rejected_schema);
    ASSERT(st.dashboard_rejected_stale_producer >= 2,
           "stale producer rejects=%lu",
           (unsigned long)st.dashboard_rejected_stale_producer);
    ASSERT(!monitor_server_is_ready(ms, NULL),
           "ready with no valid dashboard");
    /* 新鲜帧接受并 ready；随后乱序旧帧不得盖掉 */
    make_dashboard_json(json, sizeof(json), 0.0);
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    ASSERT(monitor_server_is_ready(ms, NULL), "not ready after fresh frame");
    make_dashboard_json(json, sizeof(json), -5.0);
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    monitor_server_get_freshness_stats(ms, &st);
    ASSERT(st.dashboard_accepted == 1, "accepted=%lu",
           (unsigned long)st.dashboard_accepted);
    ASSERT(st.dashboard_rejected_out_of_order == 1,
           "out-of-order not rejected");
    ASSERT(monitor_server_is_ready(ms, NULL),
           "out-of-order frame disturbed readiness");
    monitor_server_destroy(ms);
    message_bus_destroy(bus);
    PASS();
}

static void test_monitor_readiness_flip_and_remote_expiry(void) {
    TEST("monitor readiness flip + remote stats expiry/clamp");
    setenv("FLOWMOND_DASHBOARD_STALE_SEC", "1", 1);
    setenv("FLOWMOND_REMOTE_STATS_STALE_SEC", "1", 1);
    MessageBus* bus = message_bus_create("t_monitor_ready");
    ASSERT(bus != NULL, "bus create failed");
    MonitorServer* ms = monitor_server_create(bus, NULL, 18993, NULL);
    ASSERT(ms != NULL, "monitor create failed");
    char json[256];
    make_dashboard_json(json, sizeof(json), 0.0);
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    ASSERT(monitor_server_is_ready(ms, NULL), "not ready initially");

    StatsPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    snprintf(pkt.source_name, sizeof(pkt.source_name), "dead_proc");
    pkt.topic_count = 9999;  /* 畸形包：summary 必须取界 */
    pkt.producer_timestamp_sec =
        (uint32_t)(clock_now_realtime_us() / 1000000ULL);
    for (int i = 0; i < STATS_BRIDGE_MAX_TOPICS; i++) {
        snprintf(pkt.topics[i].topic, sizeof(pkt.topics[i].topic),
                 "topic_%d", i);
        pkt.topics[i].publish_count = 1;
    }
    monitor_server_inject_remote_stats(ms, &pkt);
    uint32_t topics = 0;
    uint64_t pub = 0;
    monitor_server_get_remote_stats_summary(ms, &topics, &pub, NULL, NULL);
    ASSERT(topics == STATS_BRIDGE_MAX_TOPICS,
           "topic_count not clamped: %u", topics);
    ASSERT(pub == STATS_BRIDGE_MAX_TOPICS, "pub=%lu", (unsigned long)pub);
    /* 旧生产者包拒收，不刷新死源 */
    pkt.producer_timestamp_sec -= 3600;
    monitor_server_inject_remote_stats(ms, &pkt);

    usleep(1200000);  /* pipeline 停发 + remote 源死亡 */
    ASSERT(!monitor_server_is_ready(ms, NULL),
           "readiness did not flip after pipeline stop");
    monitor_server_get_remote_stats_summary(ms, &topics, &pub, NULL, NULL);
    ASSERT(topics == 0 && pub == 0,
           "dead remote source still counted topics=%u pub=%lu",
           topics, (unsigned long)pub);
    MonitorFreshnessStats st;
    monitor_server_get_freshness_stats(ms, &st);
    ASSERT(st.remote_expired >= 1, "remote expiry not counted");
    ASSERT(st.remote_rejected >= 1, "old remote pkt not rejected");
    ASSERT(st.remote_topic_count_clamped >= 1, "clamp not counted");
    monitor_server_destroy(ms);
    message_bus_destroy(bus);
    unsetenv("FLOWMOND_DASHBOARD_STALE_SEC");
    unsetenv("FLOWMOND_REMOTE_STATS_STALE_SEC");
    PASS();
}


static void make_dashboard_json_self(char* buf, size_t sz, const char* self,
                                     double ts_offset_sec,
                                     const char* metrics) {
    snprintf(buf, sz,
             "{\"self\":\"%s\",\"timestamp\":%.3f,"
             "\"nodes\":[],\"metrics\":%s}",
             self,
             (double)clock_now_realtime_us() / 1000000.0 + ts_offset_sec,
             metrics);
}

/* ⑦ R2 负例：未来帧毒化 / 异 self 旧帧 / 重复键 / degrade
 * readiness / env 尾随垃圾。全部走真实 inject 入口。 */
static void test_monitor_r2_dashboard_negative(void) {
    TEST("monitor R2: future-poison/cross-self/dup-key/degrade-ready");
    MessageBus* bus = message_bus_create("t_monitor_r2");
    ASSERT(bus != NULL, "bus create failed");
    MonitorServer* ms = monitor_server_create(bus, NULL, 18994, NULL);
    ASSERT(ms != NULL, "monitor create failed");
    char json[640];
    MonitorFreshnessStats st;

    /* 重复键：校验取首个、前端取末个，顶层重复一律拒 */
    double now = (double)clock_now_realtime_us() / 1000000.0;
    snprintf(json, sizeof(json),
             "{\"self\":\"flow_launcher\",\"timestamp\":%.3f,"
             "\"nodes\":[],\"nodes\":[{\"name\":\"evil\"}],\"metrics\":{}}",
             now);
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    snprintf(json, sizeof(json),
             "{\"self\":\"flow_launcher\",\"self\":\"other\","
             "\"timestamp\":%.3f,\"nodes\":[],\"metrics\":{}}", now);
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    monitor_server_get_freshness_stats(ms, &st);
    ASSERT(st.dashboard_accepted == 0, "duplicate-key frame accepted");
    ASSERT(st.dashboard_rejected_schema == 2,
           "dup-key schema rejects=%lu",
           (unsigned long)st.dashboard_rejected_schema);

    /* 未来帧（偏斜窗内）接受后，真实帧不得被毒化成乱序 */
    make_dashboard_json(json, sizeof(json), 1.9);
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    make_dashboard_json(json, sizeof(json), 0.5);
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    monitor_server_get_freshness_stats(ms, &st);
    ASSERT(st.dashboard_accepted == 2,
           "real frame after future frame poisoned: accepted=%lu",
           (unsigned long)st.dashboard_accepted);
    ASSERT(monitor_server_is_ready(ms, NULL), "not ready after real frame");

    /* 异 self 旧帧不得盖新帧把 age 拉回去 */
    make_dashboard_json_self(json, sizeof(json), "other", -10.0,
        "{\"degrade\":{\"level\":0,\"timed_out_count\":0,"
        "\"node_count\":1}}");
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    monitor_server_get_freshness_stats(ms, &st);
    ASSERT(st.dashboard_accepted == 2, "cross-self old frame accepted");
    ASSERT(st.dashboard_rejected_out_of_order == 1,
           "cross-self old frame not counted out-of-order");
    ASSERT(monitor_server_dashboard_age_sec(ms) < 2.0,
           "age rolled back by cross-self frame: %.1f",
           monitor_server_dashboard_age_sec(ms));

    /* degrade 快照：生产者活着但节点降级 → not ready */
    usleep(20000);
    make_dashboard_json_self(
        json, sizeof(json), "flow_launcher", 0.0,
        "{\"degrade\":{\"level\":2,\"timed_out_count\":1,"
        "\"node_count\":3}}");
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    ASSERT(!monitor_server_is_ready(ms, NULL),
           "ready despite degrade level 2");
    usleep(20000);
    make_dashboard_json_self(
        json, sizeof(json), "flow_launcher", 0.0,
        "{\"degrade\":{\"level\":0,\"active\":false,"
        "\"timed_out_count\":0,\"node_count\":3,\"nodes\":["
        "{\"name\":\"a\",\"timed_out\":false},"
        "{\"name\":\"b\",\"timed_out\":false},"
        "{\"name\":\"c\",\"timed_out\":false}]}}");
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    ASSERT(monitor_server_is_ready(ms, NULL),
           "not ready after degrade cleared");
    monitor_server_destroy(ms);

    /* env 尾随垃圾不照收：5abc 回默认 15，-10s 帧仍可接受 */
    setenv("FLOWMOND_DASHBOARD_STALE_SEC", "5abc", 1);
    ms = monitor_server_create(bus, NULL, 18995, NULL);
    ASSERT(ms != NULL, "monitor create failed (env)");
    make_dashboard_json(json, sizeof(json), -10.0);
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    monitor_server_get_freshness_stats(ms, &st);
    ASSERT(st.dashboard_accepted == 1,
           "env '5abc' was taken as 5 (frame rejected)");
    monitor_server_destroy(ms);
    unsetenv("FLOWMOND_DASHBOARD_STALE_SEC");
    message_bus_destroy(bus);
    PASS();
}

/* ⑦ R2 负例：remote ts=0 旧包 / 同源旧包回放 / 死槽回收。 */
static void test_monitor_r2_remote_negative(void) {
    TEST("monitor R2: remote legacy/replay/dead-slot reclaim");
    MessageBus* bus = message_bus_create("t_monitor_r2_remote");
    ASSERT(bus != NULL, "bus create failed");
    MonitorServer* ms = monitor_server_create(bus, NULL, 18996, NULL);
    ASSERT(ms != NULL, "monitor create failed");
    StatsPacket pkt;
    MonitorFreshnessStats st;
    uint32_t topics = 0;
    uint64_t pub = 0;

    memset(&pkt, 0, sizeof(pkt));
    snprintf(pkt.source_name, sizeof(pkt.source_name), "proc_a");
    pkt.topic_count = 1;
    snprintf(pkt.topics[0].topic, sizeof(pkt.topics[0].topic), "t/a");
    pkt.topics[0].publish_count = 5;
    pkt.producer_timestamp_sec = 0;  /* 无时间戳旧包 */
    monitor_server_inject_remote_stats(ms, &pkt);
    monitor_server_get_remote_stats_summary(ms, &topics, &pub, NULL, NULL);
    ASSERT(topics == 0 && pub == 0, "legacy ts=0 packet accepted");

    pkt.producer_timestamp_sec =
        (uint32_t)(clock_now_realtime_us() / 1000000ULL);
    monitor_server_inject_remote_stats(ms, &pkt);
    monitor_server_get_remote_stats_summary(ms, &topics, &pub, NULL, NULL);
    ASSERT(topics == 1 && pub == 5, "fresh remote pkt lost topics=%u pub=%lu",
           topics, (unsigned long)pub);

    /* 同源旧包回放（仍在 stale 窗内）不得盖新计数 */
    pkt.producer_timestamp_sec -= 5;
    pkt.topics[0].publish_count = 999;
    monitor_server_inject_remote_stats(ms, &pkt);
    monitor_server_get_remote_stats_summary(ms, &topics, &pub, NULL, NULL);
    ASSERT(pub == 5, "replayed old packet overwrote counts pub=%lu",
           (unsigned long)pub);
    monitor_server_get_freshness_stats(ms, &st);
    ASSERT(st.remote_rejected >= 2, "remote rejects=%lu",
           (unsigned long)st.remote_rejected);
    monitor_server_destroy(ms);

    /* 死槽回收：8 源占满过期后，新源注入时扫描回收，不靠读触发 */
    setenv("FLOWMOND_REMOTE_STATS_STALE_SEC", "1", 1);
    ms = monitor_server_create(bus, NULL, 18997, NULL);
    ASSERT(ms != NULL, "monitor create failed (slots)");
    for (int i = 0; i < 8; i++) {
        memset(&pkt, 0, sizeof(pkt));
        snprintf(pkt.source_name, sizeof(pkt.source_name), "dead_%d", i);
        pkt.topic_count = 1;
        snprintf(pkt.topics[0].topic, sizeof(pkt.topics[0].topic), "t/d");
        pkt.topics[0].publish_count = 1;
        pkt.producer_timestamp_sec =
            (uint32_t)(clock_now_realtime_us() / 1000000ULL);
        monitor_server_inject_remote_stats(ms, &pkt);
    }
    usleep(1200000);  /* 8 源全死，无人读 summary */
    memset(&pkt, 0, sizeof(pkt));
    snprintf(pkt.source_name, sizeof(pkt.source_name), "new_proc");
    pkt.topic_count = 1;
    snprintf(pkt.topics[0].topic, sizeof(pkt.topics[0].topic), "t/new");
    pkt.topics[0].publish_count = 7;
    pkt.producer_timestamp_sec =
        (uint32_t)(clock_now_realtime_us() / 1000000ULL);
    monitor_server_inject_remote_stats(ms, &pkt);
    monitor_server_get_remote_stats_summary(ms, &topics, &pub, NULL, NULL);
    ASSERT(topics == 1 && pub == 7,
           "new source blocked by dead slots topics=%u pub=%lu",
           topics, (unsigned long)pub);
    monitor_server_get_freshness_stats(ms, &st);
    ASSERT(st.remote_expired >= 8, "dead slots not expired on inject: %lu",
           (unsigned long)st.remote_expired);
    monitor_server_destroy(ms);
    unsetenv("FLOWMOND_REMOTE_STATS_STALE_SEC");
    message_bus_destroy(bus);
    PASS();
}

/* ⑦ R3 负例：degrade 未知 fail-closed——不带 degrade / 字段
 * 残缺 / node_count==0 的新鲜帧都不许 ready，完整帧才 ready。
 * 全部走真实 inject 入口。 */
static void test_monitor_r3_degrade_unknown(void) {
    TEST("monitor R3: degrade unknown is not ready");
    MessageBus* bus = message_bus_create("t_monitor_r3");
    ASSERT(bus != NULL, "bus create failed");
    MonitorServer* ms = monitor_server_create(bus, NULL, 18998, NULL);
    ASSERT(ms != NULL, "monitor create failed");
    char json[640];
    MonitorFreshnessStats st;

    /* 不带 degrade：帧接受（dashboard 新鲜）但不 ready */
    make_dashboard_json_self(json, sizeof(json), "flow_launcher", -3.0, "{}");
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    ASSERT(!monitor_server_is_ready(ms, NULL),
           "ready without degrade snapshot");
    /* 字段残缺：只有 level */
    make_dashboard_json_self(json, sizeof(json), "flow_launcher", -2.0,
        "{\"degrade\":{\"level\":0}}");
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    ASSERT(!monitor_server_is_ready(ms, NULL),
           "ready with partial degrade fields");
    /* 三字段齐全但 node_count==0：无节点证据 */
    make_dashboard_json_self(json, sizeof(json), "flow_launcher", -1.0,
        "{\"degrade\":{\"level\":0,\"timed_out_count\":0,"
        "\"node_count\":0}}");
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    ASSERT(!monitor_server_is_ready(ms, NULL),
           "ready with node_count=0");
    monitor_server_get_freshness_stats(ms, &st);
    ASSERT(st.dashboard_accepted == 3,
           "unknown-degrade frames should be accepted, not dropped: %lu",
           (unsigned long)st.dashboard_accepted);
    /* 完整健康帧才 ready */
    make_dashboard_json_self(json, sizeof(json), "flow_launcher", 0.0,
        "{\"degrade\":{\"level\":0,\"active\":false,"
        "\"timed_out_count\":0,\"node_count\":2,\"nodes\":["
        "{\"name\":\"a\",\"timed_out\":false},"
        "{\"name\":\"b\",\"timed_out\":false}]}}");
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    ASSERT(monitor_server_is_ready(ms, NULL),
           "not ready after complete healthy degrade");
    monitor_server_destroy(ms);
    message_bus_destroy(bus);
    PASS();
}

/* ⑦ R4 负例：degrade 帧内对账——三字段齐全但 nodes[] 证据
 * 与汇总矛盾的帧接受展示但不 ready；一致帧才 ready。 */
static void test_monitor_r4_degrade_inconsistent(void) {
    TEST("monitor R4: degrade frame-internal consistency");
    MessageBus* bus = message_bus_create("t_monitor_r4");
    ASSERT(bus != NULL, "bus create failed");
    MonitorServer* ms = monitor_server_create(bus, NULL, 18999, NULL);
    ASSERT(ms != NULL, "monitor create failed");
    char json[768];
    MonitorFreshnessStats st;
    const char* bad[] = {
        /* nodes 缺失：只报汇总数 */
        "{\"degrade\":{\"level\":0,\"timed_out_count\":0,"
        "\"node_count\":1}}",
        /* nodes 长度与 node_count 对不上 */
        "{\"degrade\":{\"level\":0,\"timed_out_count\":0,"
        "\"node_count\":2,\"nodes\":[{\"name\":\"a\","
        "\"timed_out\":false}]}}",
        /* timed_out_count=0 但逐节点有 timed_out */
        "{\"degrade\":{\"level\":0,\"timed_out_count\":0,"
        "\"node_count\":1,\"nodes\":[{\"name\":\"a\","
        "\"timed_out\":true}]}}",
        /* active 与 level 矛盾 */
        "{\"degrade\":{\"level\":0,\"active\":true,"
        "\"timed_out_count\":0,\"node_count\":1,\"nodes\":["
        "{\"name\":\"a\",\"timed_out\":false}]}}",
        /* lost 但未 timed_out */
        "{\"degrade\":{\"level\":0,\"timed_out_count\":0,"
        "\"node_count\":1,\"nodes\":[{\"name\":\"a\","
        "\"timed_out\":false,\"lost\":true}]}}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        make_dashboard_json_self(json, sizeof(json), "flow_launcher",
                                 -5.0 + (double)i, bad[i]);
        monitor_server_inject_dashboard_json(ms, json, strlen(json));
        ASSERT(!monitor_server_is_ready(ms, NULL),
               "ready with inconsistent degrade frame %zu", i);
    }
    monitor_server_get_freshness_stats(ms, &st);
    ASSERT(st.dashboard_accepted == 5,
           "inconsistent frames should be accepted, not dropped: %lu",
           (unsigned long)st.dashboard_accepted);
    make_dashboard_json_self(
        json, sizeof(json), "flow_launcher", 0.0,
        "{\"degrade\":{\"level\":0,\"active\":false,"
        "\"timed_out_count\":0,\"node_count\":1,\"nodes\":["
        "{\"name\":\"a\",\"timed_out\":false,\"lost\":false}]}}");
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    ASSERT(monitor_server_is_ready(ms, NULL),
           "not ready after consistent healthy degrade");
    monitor_server_destroy(ms);
    message_bus_destroy(bus);
    PASS();
}

/* ⑦ R5 负例：degrade 帧内对账认身份——同名重复凑数、无
 * name 条目、条目内重复键（校验取首个 timed_out=false、
 * 前端取末个 true）都不许 ready；真一致帧才 ready。 */
static void test_monitor_r5_degrade_identity(void) {
    TEST("monitor R5: degrade node identity consistency");
    MessageBus* bus = message_bus_create("t_monitor_r5");
    ASSERT(bus != NULL, "bus create failed");
    MonitorServer* ms = monitor_server_create(bus, NULL, 19001, NULL);
    ASSERT(ms != NULL, "monitor create failed");
    char json[768];
    MonitorFreshnessStats st;
    const char* bad[] = {
        /* 同名重复两条凑 node_count=2 */
        "{\"degrade\":{\"level\":0,\"timed_out_count\":0,"
        "\"node_count\":2,\"nodes\":[{\"name\":\"a\","
        "\"timed_out\":false},{\"name\":\"a\","
        "\"timed_out\":false}]}}",
        /* 条目无 name 凑数 */
        "{\"degrade\":{\"level\":0,\"timed_out_count\":0,"
        "\"node_count\":2,\"nodes\":[{\"timed_out\":false},"
        "{\"timed_out\":false}]}}",
        /* name 空串 */
        "{\"degrade\":{\"level\":0,\"timed_out_count\":0,"
        "\"node_count\":1,\"nodes\":[{\"name\":\"\","
        "\"timed_out\":false}]}}",
        /* 条目内重复键 timed_out 首 false 末 true */
        "{\"degrade\":{\"level\":0,\"timed_out_count\":0,"
        "\"node_count\":1,\"nodes\":[{\"name\":\"a\","
        "\"timed_out\":false,\"timed_out\":true}]}}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        make_dashboard_json_self(json, sizeof(json), "flow_launcher",
                                 -5.0 + (double)i, bad[i]);
        monitor_server_inject_dashboard_json(ms, json, strlen(json));
        ASSERT(!monitor_server_is_ready(ms, NULL),
               "ready with identity-inconsistent degrade frame %zu", i);
    }
    monitor_server_get_freshness_stats(ms, &st);
    ASSERT(st.dashboard_accepted == 4,
           "identity frames should be accepted, not dropped: %lu",
           (unsigned long)st.dashboard_accepted);
    make_dashboard_json_self(
        json, sizeof(json), "flow_launcher", 0.0,
        "{\"degrade\":{\"level\":0,\"active\":false,"
        "\"timed_out_count\":0,\"node_count\":2,\"nodes\":["
        "{\"name\":\"a\",\"age_ms\":10,\"timed_out\":false},"
        "{\"name\":\"b\",\"age_ms\":20,\"timed_out\":false}]}}");
    monitor_server_inject_dashboard_json(ms, json, strlen(json));
    ASSERT(monitor_server_is_ready(ms, NULL),
           "not ready after identity-consistent healthy degrade");
    monitor_server_destroy(ms);
    message_bus_destroy(bus);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* main                                                        */
/* ══════════════════════════════════════════════════════════ */

int main(void) {
    printf("\n╔════════════════════════════════════════════╗\n");
    printf("║  Bridge / Transport stack unit tests        ║\n");
    printf("╚════════════════════════════════════════════╝\n");

    printf("\n═══ Transport (LOCAL) ═══\n");
    test_transport_local_create();
    test_transport_local_pubsub();
    test_transport_stats();
    test_transport_unsubscribe();
    test_network_transport_roundtrip();
#if !defined(_WIN32)
    test_network_transport_compact_burst();
    test_transport_ipc_qos_depth();
#else
    printf("  NetworkTransport compact TCP burst (POSIX only)  SKIP\n");
    printf("  transport IPC QoS depth (POSIX only)             SKIP\n");
#endif

    printf("\n═══ stats_bridge ═══\n");
    test_stats_bridge_open();
    test_stats_bridge_roundtrip();

    printf("\n═══ dashboard_bridge ═══\n");
    test_dashboard_bridge_single_chunk();
    test_dashboard_bridge_multi_chunk();

    printf("\n═══ ipc_channel stale/freshness ═══\n");
#if !defined(_WIN32)
    test_ipc_dead_publisher_segment_rejected();
    test_ipc_foreign_segment_rejected();
#endif
    test_ipc_closed_segment_rejected_live_path_ok();
    test_ipc_stale_message_not_delivered();
    test_ipc_freshness_future_timestamp();
    test_ipc_single_publisher_refused();
#if !defined(_WIN32)
    test_ipc_zombie_owner_rejected();
    test_ipc_pid_reuse_starttime_mismatch();
    test_ipc_publisher_restart_subscriber_heals();
    test_shm_arena_epoch_binding();
#endif
    test_monitor_freshness_wall_clock();
    test_monitor_inject_schema_and_producer_ts();
    test_monitor_readiness_flip_and_remote_expiry();
    test_monitor_r2_dashboard_negative();
    test_monitor_r2_remote_negative();
    test_monitor_r3_degrade_unknown();
    test_monitor_r4_degrade_inconsistent();
    test_monitor_r5_degrade_identity();

    printf("\n╔════════════════════════════════╗\n");
    printf("║  Tests: %3d passed, %3d failed  ║\n", g_passed, g_failed);
    printf("╚════════════════════════════════╝\n");

    return g_failed > 0 ? 1 : 0;
}
