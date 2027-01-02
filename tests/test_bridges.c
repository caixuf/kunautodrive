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
#include "fault_inject.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#if !defined(_WIN32)
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <fcntl.h>
#include <time.h>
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
    ASSERT(net_transport_allow_inbound_topic(receiver, "test/network") == 0,
           "receiver inbound allow failed");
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
            net_transport_allow_inbound_topic(receiver, "test/burst") == 0 &&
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


/* Hand-publish one raw DashboardChunk (bypasses the bridge's own
 * seq counter) so a test can stage residual chunks from a dead
 * publisher generation. */
static int publish_raw_chunk_ex(IpcChannel* pub, uint32_t seq, uint16_t idx,
                                uint16_t count, const char* text,
                                int pad_nonfinal) {
    DashboardChunk chunk;
    memset(&chunk, 0, sizeof(chunk));
    chunk.seq = seq;
    chunk.idx = idx;
    chunk.count = count;
    size_t n = strlen(text);
    if (n > DASHBOARD_CHUNK_DATA_SIZE) n = DASHBOARD_CHUNK_DATA_SIZE;
    memcpy(chunk.data, text, n);
    /* A real publisher's non-final chunks are always full
     * (R11 shape gate); pad with '.' so staged chunks match
     * the wire shape unless a test asks for a short chunk. */
    if (pad_nonfinal && count > 1 && idx + 1 < count &&
        n < DASHBOARD_CHUNK_DATA_SIZE)
        memset(chunk.data + n, '.', DASHBOARD_CHUNK_DATA_SIZE - n);
    return ipc_channel_publish(pub, DASHBOARD_BRIDGE_TOPIC,
                               "monitor_node", &chunk, sizeof(chunk));
}

static int publish_raw_chunk(IpcChannel* pub, uint32_t seq, uint16_t idx,
                             uint16_t count, const char* text) {
    return publish_raw_chunk_ex(pub, seq, idx, count, text, 1);
}

/* Malformed short non-final chunk (R11 negative). */
static int publish_raw_chunk_short(IpcChannel* pub, uint32_t seq,
                                   uint16_t idx, uint16_t count,
                                   const char* text) {
    return publish_raw_chunk_ex(pub, seq, idx, count, text, 0);
}

static int sink_received(JsonSink* s) {
    pthread_mutex_lock(&s->m);
    int n = s->received;
    pthread_mutex_unlock(&s->m);
    return n;
}

static int wait_sink_received(JsonSink* s, int want, int timeout_ms) {
    for (int waited = 0; waited < timeout_ms; waited += 10) {
        if (sink_received(s) >= want) return 1;
        usleep(10000);
    }
    return sink_received(s) >= want;
}

/* R9: reassembly is bound to the channel epoch. A residual
 * partial snapshot from a dead publisher generation must not
 * splice with the next generation's chunks under the same seq
 * (seq restarts at 1 per incarnation). Also: same seq+epoch
 * with a different count is crosstalk and must be dropped. */
/* Every ASSERT in this test goes through EPOCH_ASSERT -> goto
 * cleanup: a bare ASSERT-return leaked the live publisher and
 * cascaded "already has a live publisher" into every later
 * dashboard test (CI 2027-01-02 build-asan). Cleanup is NULL-safe
 * and runs exactly once, on both pass and fail paths. */
#define EPOCH_ASSERT(cond, fmt, ...)                                     \
    do {                                                                 \
        if (!(cond)) { FAIL(fmt, ##__VA_ARGS__); goto cleanup; }         \
    } while (0)

static void test_dashboard_bridge_epoch_binding(void) {
    TEST("dashboard_bridge reassembly bound to channel epoch");
    IpcChannel* pub = NULL;
    IpcChannel* sub = NULL;
    JsonSink s;
    memset(&s, 0, sizeof(s));
    pthread_mutex_init(&s.m, NULL);

    pub = dashboard_bridge_publisher_open();
    EPOCH_ASSERT(pub != NULL, "publisher open failed");

    sub = open_dashboard_subscriber_retry(&s);
    EPOCH_ASSERT(sub != NULL, "subscriber open failed");
    ipc_channel_start(sub);
    usleep(50000);

    IpcChannelHealth health;
    memset(&health, 0, sizeof(health));
    EPOCH_ASSERT(ipc_channel_get_health(sub, &health) == 0,
                 "health failed");
    uint64_t old_epoch = health.epoch;
    EPOCH_ASSERT(old_epoch != 0, "subscriber not bound to an epoch");
    EPOCH_ASSERT(ipc_channel_get_epoch(sub) == old_epoch,
                 "get_epoch disagrees with health.epoch");

    /* Stage a residual chunk: seq=777 count=2, only idx=0 ever
     * arrives from this generation. A single-chunk marker after
     * it proves (serial delivery) the residual was processed. */
    EPOCH_ASSERT(publish_raw_chunk(pub, 777, 0, 2, "OLD-GEN-HEAD") == 0,
                 "raw idx0 publish failed");
    EPOCH_ASSERT(publish_raw_chunk(pub, 0, 0, 1, "marker1") == 0,
                 "marker publish failed");
    EPOCH_ASSERT(wait_sink_received(&s, 1, 5000),
                 "marker not delivered");

    /* Publisher incarnation ends; a new one takes the channel
     * (new epoch) and the subscriber heals onto it. */
    ipc_channel_close(pub);
    pub = NULL;
    for (int i = 0; i < 50 && !pub; i++) {
        pub = dashboard_bridge_publisher_open();
        if (!pub) usleep(100000);
    }
    EPOCH_ASSERT(pub != NULL, "second publisher open failed");
    int healed = 0;
    int waited_ms = 0;
    int health_rc = -1;
    for (int i = 0; i < 80 && !healed; i++) {
        health_rc = ipc_channel_get_health(sub, &health);
        if (health_rc == 0 &&
            health.epoch != 0 && health.epoch != old_epoch &&
            health.reconnect_count >= 1)
            healed = 1;
        else {
            usleep(100000);
            waited_ms += 100;
        }
    }
    if (!healed) {
        FAIL("subscriber did not heal to new epoch "
             "(old_epoch=%llu current_epoch=%llu reconnect_count=%llu "
             "waited_ms=%d health_rc=%d degraded=%d)",
             (unsigned long long)old_epoch,
             (unsigned long long)health.epoch,
             (unsigned long long)health.reconnect_count,
             waited_ms, health_rc, (int)health.degraded);
        goto cleanup;
    }

    /* New generation, same seq, only idx=1: with seq-only
     * keying this would complete the old residual mask and
     * splice OLD-GEN-HEAD + NEW-GEN-TAIL into a fake JSON. */
    EPOCH_ASSERT(publish_raw_chunk(pub, 777, 1, 2, "NEW-GEN-TAIL") == 0,
                 "raw idx1 publish failed");
    usleep(600000);
    EPOCH_ASSERT(sink_received(&s) == 1,
                 "cross-generation splice delivered (received=%d)",
                 sink_received(&s));

    /* The new generation's own idx=0 completes its snapshot. */
    EPOCH_ASSERT(publish_raw_chunk(pub, 777, 0, 2, "NEW-GEN-HEAD") == 0,
                 "raw new idx0 publish failed");
    EPOCH_ASSERT(wait_sink_received(&s, 2, 5000),
                 "new-generation snapshot not delivered");
    pthread_mutex_lock(&s.m);
    int head_ok = s.last &&
        strncmp(s.last, "NEW-GEN-HEAD", 12) == 0;
    int tail_ok = s.last &&
        s.last_len == (size_t)DASHBOARD_CHUNK_DATA_SIZE + 12 &&
        strncmp(s.last + DASHBOARD_CHUNK_DATA_SIZE,
                "NEW-GEN-TAIL", 12) == 0;
    pthread_mutex_unlock(&s.m);
    EPOCH_ASSERT(head_ok, "snapshot head is not the new generation's");
    EPOCH_ASSERT(tail_ok, "snapshot tail/len mismatch");

    /* Same seq+epoch, different count: crosstalk, dropped. */
    EPOCH_ASSERT(publish_raw_chunk(pub, 888, 0, 2, "COUNT-A") == 0,
                 "count idx0 publish failed");
    EPOCH_ASSERT(publish_raw_chunk(pub, 888, 1, 3, "COUNT-B") == 0,
                 "count crosstalk publish failed");
    usleep(400000);
    EPOCH_ASSERT(sink_received(&s) == 2,
                 "count-crosstalk chunk spliced (received=%d)",
                 sink_received(&s));
    EPOCH_ASSERT(publish_raw_chunk(pub, 888, 1, 2, "COUNT-TAIL") == 0,
                 "count idx1 publish failed");
    EPOCH_ASSERT(wait_sink_received(&s, 3, 5000),
                 "matching-count snapshot not delivered");

    PASS();
cleanup:
    if (sub) ipc_channel_stop(sub);
    free(s.last);
    if (sub) dashboard_bridge_subscriber_close(sub);
    if (pub) ipc_channel_close(pub);
    pthread_mutex_destroy(&s.m);
}

#undef EPOCH_ASSERT

/* R10: duplicate-chunk crosstalk, count crosstalk via idx=0,
 * and single-chunk superseding a partial. Each rejection must
 * leave the reassembler usable for the next snapshot. */
static void test_dashboard_bridge_reassembly_crosstalk(void) {
    TEST("dashboard_bridge duplicate/count crosstalk dropped");
    IpcChannel* pub = dashboard_bridge_publisher_open();
    ASSERT(pub != NULL, "publisher open failed");
    JsonSink s;
    memset(&s, 0, sizeof(s));
    pthread_mutex_init(&s.m, NULL);
    IpcChannel* sub = open_dashboard_subscriber_retry(&s);
    ASSERT(sub != NULL, "subscriber open failed");
    ipc_channel_start(sub);
    usleep(50000);

    /* Duplicate idx with different content: whole snapshot
     * discarded, OLD0+NEW1+tail must never deliver. */
    ASSERT(publish_raw_chunk(pub, 901, 0, 3, "OLD0") == 0, "pub 901/0");
    ASSERT(publish_raw_chunk(pub, 901, 1, 3, "OLD1") == 0, "pub 901/1");
    ASSERT(publish_raw_chunk(pub, 901, 1, 3, "NEW1") == 0, "pub 901/1 dup");
    ASSERT(publish_raw_chunk(pub, 901, 2, 3, "TAIL") == 0, "pub 901/2");
    usleep(250000);
    ASSERT(sink_received(&s) == 0,
           "duplicate-content splice delivered (received=%d)",
           sink_received(&s));

    /* Rejection leaves the reassembler usable; identical
     * duplicate is idempotent and still completes once. */
    ASSERT(publish_raw_chunk(pub, 902, 0, 2, "HEAD-A") == 0, "pub 902/0");
    ASSERT(publish_raw_chunk(pub, 902, 0, 2, "HEAD-A") == 0, "pub 902/0 dup");
    ASSERT(publish_raw_chunk(pub, 902, 1, 2, "TAIL-A") == 0, "pub 902/1");
    ASSERT(wait_sink_received(&s, 1, 5000),
           "snapshot after crosstalk rejection not delivered");

    /* Count crosstalk via idx=0 must not destroy the partial:
     * count=3 {0,1}, then idx0 count=2 dropped, idx2 count=3
     * still completes the original snapshot. */
    ASSERT(publish_raw_chunk(pub, 903, 0, 3, "C0") == 0, "pub 903/0");
    ASSERT(publish_raw_chunk(pub, 903, 1, 3, "C1") == 0, "pub 903/1");
    ASSERT(publish_raw_chunk(pub, 903, 0, 2, "EVIL") == 0, "pub 903 evil");
    ASSERT(publish_raw_chunk(pub, 903, 2, 3, "C2") == 0, "pub 903/2");
    ASSERT(wait_sink_received(&s, 2, 5000),
           "partial destroyed by count crosstalk via idx0");
    pthread_mutex_lock(&s.m);
    int head_ok = s.last && strncmp(s.last, "C0", 2) == 0;
    pthread_mutex_unlock(&s.m);
    ASSERT(head_ok, "count-crosstalk chunk replaced snapshot head");

    /* Single-chunk supersedes a partial: completing the older
     * partial afterwards must not deliver stale JSON. */
    ASSERT(publish_raw_chunk(pub, 904, 0, 2, "STALE-HEAD") == 0, "pub 904/0");
    ASSERT(publish_raw_chunk(pub, 0, 0, 1, "fresh-single") == 0, "pub single");
    ASSERT(wait_sink_received(&s, 3, 5000), "single-chunk not delivered");
    ASSERT(publish_raw_chunk(pub, 904, 1, 2, "STALE-TAIL") == 0, "pub 904/1");
    usleep(250000);
    ASSERT(sink_received(&s) == 3,
           "stale partial delivered after single-chunk (received=%d)",
           sink_received(&s));

    ipc_channel_stop(sub);
    free(s.last);
    dashboard_bridge_subscriber_close(sub);
    ipc_channel_close(pub);
    PASS();
}


/* R11: short non-final chunk must not splice residual bytes
 * of the previous snapshot; regressed/replayed seq must not
 * deliver after a newer snapshot; malformed single-chunk
 * shapes (idx!=0, seq!=0 with count=1) dropped. Every
 * rejection leaves the reassembler usable. */
static void test_dashboard_bridge_chunk_shape_seq(void) {
    TEST("dashboard_bridge short chunk + seq monotonic");
    IpcChannel* pub = dashboard_bridge_publisher_open();
    ASSERT(pub != NULL, "publisher open failed");
    JsonSink s;
    memset(&s, 0, sizeof(s));
    pthread_mutex_init(&s.m, NULL);
    IpcChannel* sub = open_dashboard_subscriber_retry(&s);
    ASSERT(sub != NULL, "subscriber open failed");
    ipc_channel_start(sub);
    usleep(50000);

    ASSERT(publish_raw_chunk(pub, 1001, 0, 2, "OLDHEAD") == 0, "pub 1001/0");
    ASSERT(publish_raw_chunk(pub, 1001, 1, 2, "OLDTAIL") == 0, "pub 1001/1");
    ASSERT(wait_sink_received(&s, 1, 5000), "baseline snapshot missing");

    /* Short non-final: 'B' + tail previously delivered
     * len=full+tail headed "BLDHEAD" (residual splice). */
    ASSERT(publish_raw_chunk_short(pub, 1002, 0, 2, "B") == 0, "pub 1002/0");
    ASSERT(publish_raw_chunk(pub, 1002, 1, 2, "Z") == 0, "pub 1002/1");
    usleep(300000);
    ASSERT(sink_received(&s) == 1,
           "short non-final chunk spliced (received=%d)",
           sink_received(&s));

    /* Regressed and replayed seq after delivery: stale. */
    ASSERT(publish_raw_chunk(pub, 1000, 0, 2, "STALE") == 0, "pub 1000/0");
    ASSERT(publish_raw_chunk(pub, 1000, 1, 2, "STALE-T") == 0, "pub 1000/1");
    ASSERT(publish_raw_chunk(pub, 1001, 0, 2, "REPLAY") == 0, "pub replay/0");
    ASSERT(publish_raw_chunk(pub, 1001, 1, 2, "REPLAY-T") == 0, "pub replay/1");
    usleep(300000);
    ASSERT(sink_received(&s) == 1,
           "regressed/replayed seq delivered (received=%d)",
           sink_received(&s));

    /* Malformed single-chunk shapes. */
    ASSERT(publish_raw_chunk(pub, 0, 5, 1, "bad-idx") == 0, "pub bad idx");
    ASSERT(publish_raw_chunk(pub, 999, 0, 1, "bad-seq") == 0, "pub bad seq");
    usleep(300000);
    ASSERT(sink_received(&s) == 1,
           "malformed single chunk delivered (received=%d)",
           sink_received(&s));

    /* Rejections leave the reassembler usable. */
    ASSERT(publish_raw_chunk(pub, 1003, 0, 2, "NEWHEAD") == 0, "pub 1003/0");
    ASSERT(publish_raw_chunk(pub, 1003, 1, 2, "NEWTAIL") == 0, "pub 1003/1");
    ASSERT(wait_sink_received(&s, 2, 5000),
           "snapshot after rejections not delivered");
    pthread_mutex_lock(&s.m);
    int head_ok = s.last && strncmp(s.last, "NEWHEAD", 7) == 0;
    pthread_mutex_unlock(&s.m);
    ASSERT(head_ok, "post-rejection snapshot head wrong");

    /* R12: a short chunk for a never-seen far-future seq is
     * dropped only -- it must not raise the barrier to
     * 100000 and kill every legitimate snapshot after it. */
    ASSERT(publish_raw_chunk_short(pub, 100000, 0, 2, "F") == 0,
           "pub far short");
    ASSERT(publish_raw_chunk(pub, 1004, 0, 2, "AFTERFAR") == 0,
           "pub 1004/0");
    ASSERT(publish_raw_chunk(pub, 1004, 1, 2, "TAIL4") == 0,
           "pub 1004/1");
    ASSERT(wait_sink_received(&s, 3, 5000),
           "far-future short chunk poisoned the barrier");

    /* R12: a short chunk inside the live partial still
     * poisons that seq -- the snapshot can never complete. */
    ASSERT(publish_raw_chunk(pub, 1005, 0, 3, "P0") == 0, "pub 1005/0");
    ASSERT(publish_raw_chunk_short(pub, 1005, 1, 3, "x") == 0,
           "pub 1005 short");
    ASSERT(publish_raw_chunk(pub, 1005, 2, 3, "P2") == 0, "pub 1005/2");
    usleep(300000);
    ASSERT(sink_received(&s) == 3,
           "short chunk inside live partial completed (received=%d)",
           sink_received(&s));
    ASSERT(publish_raw_chunk(pub, 1006, 0, 2, "LASTHEAD") == 0,
           "pub 1006/0");
    ASSERT(publish_raw_chunk(pub, 1006, 1, 2, "LASTTAIL") == 0,
           "pub 1006/1");
    ASSERT(wait_sink_received(&s, 4, 5000),
           "snapshot after poisoned partial not delivered");

    /* R13: a short chunk with the live partial's seq but a
     * different count is crosstalk, not part of the partial:
     * drop it and keep the partial (R9/R10 count rule), do
     * not poison the seq. The original tail still completes
     * the original snapshot. */
    ASSERT(publish_raw_chunk(pub, 1007, 0, 2, "KEEPHEAD") == 0,
           "pub 1007/0");
    ASSERT(publish_raw_chunk_short(pub, 1007, 1, 3, "x") == 0,
           "pub 1007 short count-mismatch");
    ASSERT(publish_raw_chunk(pub, 1007, 1, 2, "KEEPTAIL") == 0,
           "pub 1007/1");
    ASSERT(wait_sink_received(&s, 5, 5000),
           "count-mismatched short chunk poisoned live partial");
    pthread_mutex_lock(&s.m);
    int keep_ok = s.last && strncmp(s.last, "KEEPHEAD", 8) == 0;
    pthread_mutex_unlock(&s.m);
    ASSERT(keep_ok, "partial head replaced by crosstalk chunk");

    ipc_channel_stop(sub);
    free(s.last);
    dashboard_bridge_subscriber_close(sub);
    ipc_channel_close(pub);
    PASS();
}

/* R11: callback may nest ipc_channel_recv_once on its own
 * channel (previously POSIX self-deadlock under the
 * reassembly lock, Windows recursed); close attempts from
 * inside the callback are refused and the channel keeps
 * working. No recv thread: delivery is recv_once-driven. */
typedef struct {
    IpcChannel* pub;
    IpcChannel* sub;
    _Atomic int received;
    _Atomic int nested_rc;
    char order[4];
} NestedCtx;

static void nested_cb(const char* json, size_t len, void* ud) {
    NestedCtx* c = (NestedCtx*)ud;
    int n = atomic_fetch_add(&c->received, 1);
    if (n < 3) c->order[n] = (len > 0) ? json[0] : '?';
    if (n == 0) {
        /* Refused, must not deadlock or kill the channel. */
        dashboard_bridge_subscriber_close(c->sub);
        ipc_channel_close(c->sub);
        const char* second = "2-second";
        dashboard_bridge_publish(c->pub, second, strlen(second));
        int rc = ipc_channel_recv_once(c->sub, 3000);
        atomic_store(&c->nested_rc, rc);
    }
}

static void test_dashboard_bridge_nested_recv_once(void) {
    TEST("dashboard_bridge nested recv_once in callback");
    IpcChannel* pub = dashboard_bridge_publisher_open();
    ASSERT(pub != NULL, "publisher open failed");
    NestedCtx c;
    memset(&c, 0, sizeof(c));
    c.pub = pub;
    atomic_store(&c.nested_rc, -99);
    IpcChannel* sub = NULL;
    for (int i = 0; i < 20 && !sub; i++) {
        sub = dashboard_bridge_subscriber_open(nested_cb, &c);
        if (!sub) usleep(50000);
    }
    ASSERT(sub != NULL, "subscriber open failed");
    c.sub = sub;

    const char* first = "1-first";
    ASSERT(dashboard_bridge_publish(pub, first, strlen(first)) == 0,
           "publish first failed");
    ASSERT(ipc_channel_recv_once(sub, 3000) == 0, "outer recv_once failed");
    ASSERT(atomic_load(&c.received) == 2,
           "nested snapshot not delivered (received=%d)",
           atomic_load(&c.received));
    ASSERT(atomic_load(&c.nested_rc) == 0,
           "nested recv_once rc=%d", atomic_load(&c.nested_rc));
    ASSERT(c.order[0] == '1' && c.order[1] == '2',
           "delivery order wrong: %c%c", c.order[0], c.order[1]);

    dashboard_bridge_subscriber_close(sub);
    ipc_channel_close(pub);
    PASS();
}


/* R12: cross-subscriber nested cycle A->B->A. A's callback
 * nests recv_once(B); B's callback nests recv_once(A) again.
 * With a single TLS slot the inner A delivery saw only B,
 * re-took A's delivery_lock, and self-deadlocked on POSIX
 * (Windows recursed). Delivery-stack detection must let
 * the inner A snapshot through, in order, no hang. */
typedef struct CycleCtx CycleCtx;
typedef struct {
    CycleCtx* shared;
    int       is_a;
} CycleSide;
struct CycleCtx {
    IpcChannel* pub;
    IpcChannel* sub_a;
    IpcChannel* sub_b;
    _Atomic int a_received;
    _Atomic int b_received;
    _Atomic int nested_b_rc;
    _Atomic int nested_a_rc;
    char order[8];
    _Atomic int order_n;
    CycleSide side_a;
    CycleSide side_b;
};

static void cycle_cb(const char* json, size_t len, void* ud) {
    CycleSide* side = (CycleSide*)ud;
    CycleCtx* c = side->shared;
    int slot = atomic_fetch_add(&c->order_n, 1);
    if (slot < 7) c->order[slot] = (len > 0) ? json[0] : '?';
    if (side->is_a) {
        int n = atomic_fetch_add(&c->a_received, 1);
        if (n == 0) {
            const char* second = "2-second";
            dashboard_bridge_publish(c->pub, second, strlen(second));
            int rc = ipc_channel_recv_once(c->sub_b, 3000);
            atomic_store(&c->nested_b_rc, rc);
        }
    } else {
        int n = atomic_fetch_add(&c->b_received, 1);
        if (n == 0) {
            int rc = ipc_channel_recv_once(c->sub_a, 3000);
            atomic_store(&c->nested_a_rc, rc);
        }
    }
}

static void test_dashboard_bridge_nested_cycle(void) {
    TEST("dashboard_bridge nested cycle A-B-A");
    IpcChannel* pub = dashboard_bridge_publisher_open();
    ASSERT(pub != NULL, "publisher open failed");
    CycleCtx c;
    memset(&c, 0, sizeof(c));
    c.pub = pub;
    c.side_a.shared = &c; c.side_a.is_a = 1;
    c.side_b.shared = &c; c.side_b.is_a = 0;
    atomic_store(&c.nested_b_rc, -99);
    atomic_store(&c.nested_a_rc, -99);
    IpcChannel* sub_a = NULL;
    IpcChannel* sub_b = NULL;
    for (int i = 0; i < 20 && !sub_a; i++) {
        sub_a = dashboard_bridge_subscriber_open(cycle_cb, &c.side_a);
        if (!sub_a) usleep(50000);
    }
    for (int i = 0; i < 20 && !sub_b; i++) {
        sub_b = dashboard_bridge_subscriber_open(cycle_cb, &c.side_b);
        if (!sub_b) usleep(50000);
    }
    ASSERT(sub_a != NULL && sub_b != NULL, "subscriber open failed");
    c.sub_a = sub_a;
    c.sub_b = sub_b;

    const char* first = "1-first";
    ASSERT(dashboard_bridge_publish(pub, first, strlen(first)) == 0,
           "publish first failed");
    /* Outer A delivery; B still has "1-first" pending, A
     * gets "2-second" in the innermost delivery. */
    ASSERT(ipc_channel_recv_once(sub_a, 3000) == 0,
           "outer recv_once A failed (cycle deadlock?)");
    ASSERT(atomic_load(&c.a_received) == 2,
           "A received %d, want 2", atomic_load(&c.a_received));
    ASSERT(atomic_load(&c.b_received) == 1,
           "B received %d, want 1", atomic_load(&c.b_received));
    ASSERT(atomic_load(&c.nested_b_rc) == 0,
           "nested recv B rc=%d", atomic_load(&c.nested_b_rc));
    ASSERT(atomic_load(&c.nested_a_rc) == 0,
           "nested recv A rc=%d", atomic_load(&c.nested_a_rc));
    ASSERT(c.order[0] == '1' && c.order[1] == '1' && c.order[2] == '2',
           "cycle order wrong: %c%c%c",
           c.order[0], c.order[1], c.order[2]);

    dashboard_bridge_subscriber_close(sub_a);
    dashboard_bridge_subscriber_close(sub_b);
    ipc_channel_close(pub);
    PASS();
}

/* R12: raw ipc cross-channel nested close of the OUTER
 * channel. A callback nests recv_once(B); B callback tries
 * close/stop(A). With a single TLS stamp only B was
 * visible, so close(A) drain-waited on A's in-flight
 * delivery -- its own stack frame -- forever. Stack
 * detection must refuse both, leave A working, and a
 * normal close afterwards must succeed. */
typedef struct XCloseCtx XCloseCtx;
typedef struct {
    XCloseCtx* shared;
    int        is_a;
} XCloseSide;
struct XCloseCtx {
    IpcChannel* sub_a;
    IpcChannel* sub_b;
    _Atomic int a_received;
    _Atomic int b_received;
    _Atomic int nested_rc;
    XCloseSide side_a;
    XCloseSide side_b;
};

static void xclose_cb(const Message* msg, void* ud) {
    (void)msg;
    XCloseSide* side = (XCloseSide*)ud;
    XCloseCtx* c = side->shared;
    if (side->is_a) {
        int n = atomic_fetch_add(&c->a_received, 1);
        if (n == 0) {
            int rc = ipc_channel_recv_once(c->sub_b, 3000);
            atomic_store(&c->nested_rc, rc);
        }
    } else {
        atomic_fetch_add(&c->b_received, 1);
        /* Both must be refused (A is an outer delivery on
         * this thread's stack), not drain-wait forever. */
        ipc_channel_close(c->sub_a);
        ipc_channel_stop(c->sub_a);
    }
}

static void test_ipc_nested_close_outer_refused(void) {
    TEST("ipc nested close of outer channel refused");
    char name_a[96], name_b[96];
    snprintf(name_a, sizeof(name_a), "test_xclose_a_%ld", (long)getpid());
    snprintf(name_b, sizeof(name_b), "test_xclose_b_%ld", (long)getpid());
    IpcChannel* pub_a = ipc_channel_open(name_a, IPC_ROLE_PUBLISHER, 8);
    IpcChannel* pub_b = ipc_channel_open(name_b, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub_a != NULL && pub_b != NULL, "publisher open failed");
    XCloseCtx c;
    memset(&c, 0, sizeof(c));
    c.side_a.shared = &c; c.side_a.is_a = 1;
    c.side_b.shared = &c; c.side_b.is_a = 0;
    atomic_store(&c.nested_rc, -99);
    IpcChannel* sub_a = ipc_channel_open(name_a, IPC_ROLE_SUBSCRIBER, 8);
    IpcChannel* sub_b = ipc_channel_open(name_b, IPC_ROLE_SUBSCRIBER, 8);
    ASSERT(sub_a != NULL && sub_b != NULL, "subscriber open failed");
    c.sub_a = sub_a;
    c.sub_b = sub_b;
    ASSERT(ipc_channel_subscribe(sub_a, xclose_cb, &c.side_a) == 0,
           "subscribe A failed");
    ASSERT(ipc_channel_subscribe(sub_b, xclose_cb, &c.side_b) == 0,
           "subscribe B failed");

    int v = 1;
    ASSERT(ipc_channel_publish(pub_b, "t/x", "xclose", &v, sizeof(v)) == 0,
           "publish B failed");
    ASSERT(ipc_channel_publish(pub_a, "t/x", "xclose", &v, sizeof(v)) == 0,
           "publish A failed");
    ASSERT(ipc_channel_recv_once(sub_a, 3000) == 0,
           "outer recv_once A failed (nested close deadlock?)");
    ASSERT(atomic_load(&c.a_received) == 1 &&
           atomic_load(&c.b_received) == 1,
           "nested delivery counts a=%d b=%d",
           atomic_load(&c.a_received), atomic_load(&c.b_received));
    ASSERT(atomic_load(&c.nested_rc) == 0,
           "nested recv B rc=%d", atomic_load(&c.nested_rc));

    /* A survived the refused close/stop: still delivers. */
    v = 2;
    ASSERT(ipc_channel_publish(pub_a, "t/x", "xclose", &v, sizeof(v)) == 0,
           "publish A2 failed");
    ASSERT(ipc_channel_recv_once(sub_a, 3000) == 0,
           "A broken after refused nested close");
    ASSERT(atomic_load(&c.a_received) == 2,
           "A second delivery missing (%d)",
           atomic_load(&c.a_received));

    ipc_channel_close(sub_a);
    ipc_channel_close(sub_b);
    ipc_channel_close(pub_a);
    ipc_channel_close(pub_b);
    PASS();
}

/* R11: subscriber_close drains a pending/in-progress
 * recv_once delivery instead of freeing reassembly state
 * under it. Callback blocks on a gate; close must not
 * return until the callback is released. */
typedef struct {
    _Atomic int entered;
    _Atomic int release_gate;
    _Atomic int received;
} GateCtx;

static void gate_cb(const char* json, size_t len, void* ud) {
    (void)json; (void)len;
    GateCtx* c = (GateCtx*)ud;
    atomic_store(&c->entered, 1);
    while (!atomic_load(&c->release_gate)) usleep(5000);
    atomic_fetch_add(&c->received, 1);
}

typedef struct { IpcChannel* ch; _Atomic int done; } CloseArg;

static void* close_thread_fn(void* arg) {
    CloseArg* a = (CloseArg*)arg;
    dashboard_bridge_subscriber_close(a->ch);
    atomic_store(&a->done, 1);
    return NULL;
}

static void* recv_once_thread_fn(void* arg) {
    CloseArg* a = (CloseArg*)arg;
    ipc_channel_recv_once(a->ch, 5000);
    atomic_store(&a->done, 1);
    return NULL;
}

static void test_dashboard_bridge_close_drains_delivery(void) {
    TEST("dashboard_bridge close drains recv_once delivery");
    IpcChannel* pub = dashboard_bridge_publisher_open();
    ASSERT(pub != NULL, "publisher open failed");
    GateCtx c;
    memset(&c, 0, sizeof(c));
    IpcChannel* sub = NULL;
    for (int i = 0; i < 20 && !sub; i++) {
        sub = dashboard_bridge_subscriber_open(gate_cb, &c);
        if (!sub) usleep(50000);
    }
    ASSERT(sub != NULL, "subscriber open failed");

    const char* json = "{\"gated\":true}";
    ASSERT(dashboard_bridge_publish(pub, json, strlen(json)) == 0,
           "publish failed");
    CloseArg recv_arg = { sub, 0 };
    pthread_t recv_thr;
    ASSERT(pthread_create(&recv_thr, NULL, recv_once_thread_fn,
                          &recv_arg) == 0, "recv thread create failed");
    for (int i = 0; i < 500 && !atomic_load(&c.entered); i++)
        usleep(10000);
    ASSERT(atomic_load(&c.entered), "callback never entered");

    CloseArg close_arg = { sub, 0 };
    pthread_t close_thr;
    ASSERT(pthread_create(&close_thr, NULL, close_thread_fn,
                          &close_arg) == 0, "close thread create failed");
    usleep(400000);
    ASSERT(!atomic_load(&close_arg.done),
           "close returned while delivery callback still running");
    atomic_store(&c.release_gate, 1);
    pthread_join(close_thr, NULL);
    pthread_join(recv_thr, NULL);
    ASSERT(atomic_load(&close_arg.done), "close never completed");
    ASSERT(atomic_load(&c.received) == 1,
           "gated snapshot lost (received=%d)", atomic_load(&c.received));

    ipc_channel_close(pub);
    PASS();
}

/* R10: get_epoch reports 0 once closing begins (retained
 * tombstone), matching the other getters; before close it
 * reports the bound generation. */
static void test_ipc_get_epoch_closing(void) {
    TEST("ipc_channel get_epoch zero after close");
    char name[96];
    snprintf(name, sizeof(name), "test_epoch_close_%ld", (long)getpid());
    IpcChannel* pub = ipc_channel_open(name, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "publisher open failed");
    IpcChannel* sub = ipc_channel_open(name, IPC_ROLE_SUBSCRIBER, 8);
    ASSERT(sub != NULL, "subscriber open failed");
    ASSERT(ipc_channel_get_epoch(sub) != 0,
           "bound subscriber reports epoch 0");
    ASSERT(ipc_channel_retain(sub) == sub, "retain failed");
    ipc_channel_close(sub);
    ASSERT(ipc_channel_get_epoch(sub) == 0,
           "closing tombstone still reports old epoch");
    ipc_channel_release(sub);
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
    /* The segment file can appear before the publisher finishes
     * writing the header (load-dependent): rescan for a few
     * seconds instead of assuming first sight means ready. */
    int tampered = 0;
    for (int attempt = 0; attempt < 250 && !tampered; attempt++) {
        uint64_t* qwords = (uint64_t*)p;
        size_t nq = (size_t)st.st_size / sizeof(uint64_t);
        for (size_t i = 0; i < nq && !tampered; i++) {
            if (qwords[i] == start) { qwords[i] = start + 1; tampered = 1; }
        }
        if (!tampered) usleep(20000);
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

/* ── R3 must-fix regressions ─────────────────────────────── */

static void test_ipc_heartbeat_future_skew(void) {
    TEST("ipc heartbeat: future skew judged stale (M4)");
    uint64_t now = 100000000ULL;
    ASSERT(ipc_channel_heartbeat_is_stale(0, now), "zero hb not stale");
    ASSERT(!ipc_channel_heartbeat_is_stale(now, now), "now hb stale");
    ASSERT(!ipc_channel_heartbeat_is_stale(now + 500000ULL, now),
           "within-skew future hb stale");
    ASSERT(ipc_channel_heartbeat_is_stale(now + 2000000ULL, now),
           "far-future hb not stale (never ages out)");
    ASSERT(ipc_channel_heartbeat_is_stale(UINT64_MAX - 10, now),
           "overflow future hb not stale");
    ASSERT(ipc_channel_heartbeat_is_stale(now - 16000000ULL, now),
           "aged hb not stale");
    ASSERT(!ipc_channel_heartbeat_is_stale(now - 14000000ULL, now),
           "within-timeout hb stale");
    PASS();
}

#if !defined(_WIN32)
static void test_ipc_draining_state_explicit(void) {
    TEST("ipc draining: degraded stays while draining fresh frames");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "drain");
    stale_test_unlink(channel);
    IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "publisher open failed");
    IpcChannel* sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
    ASSERT(sub != NULL, "subscriber open failed");
    LocalCounter c; memset(&c, 0, sizeof(c));
    pthread_mutex_init(&c.m, NULL);
    ipc_channel_subscribe(sub, local_counter_cb, &c);
    for (int v = 1; v <= 3; v++)
        ASSERT(ipc_channel_publish(pub, "t/drain", "pub", &v, sizeof(v)) == 0,
               "publish %d failed", v);
    ipc_channel_close(pub);  /* owner cleared: degraded, frames still fresh */

    IpcChannelHealth h;
    ASSERT(ipc_channel_get_health(sub, &h) == 0, "health failed");
    ASSERT(h.degraded, "closed publisher not degraded");
    ASSERT(h.draining,
           "draining not dynamic before first drain read (lag)");
    ASSERT(ipc_channel_recv_once(sub, 1000) == 0, "drain recv 1 failed");
    ASSERT(ipc_channel_get_health(sub, &h) == 0, "health2 failed");
    ASSERT(h.degraded && h.draining,
           "draining frame cleared degraded (degraded=%d draining=%d)",
           h.degraded, h.draining);
    ASSERT(ipc_channel_recv_once(sub, 1000) == 0, "drain recv 2 failed");
    ASSERT(ipc_channel_recv_once(sub, 1000) == 0, "drain recv 3 failed");
    ASSERT(ipc_channel_recv_once(sub, 300) != 0, "phantom 4th frame");
    ASSERT(ipc_channel_get_health(sub, &h) == 0, "health3 failed");
    ASSERT(h.degraded && !h.draining,
           "after drain: degraded=%d draining=%d", h.degraded, h.draining);
    pthread_mutex_lock(&c.m); int cnt = c.count; pthread_mutex_unlock(&c.m);
    ipc_channel_close(sub);
    stale_test_unlink(channel);
    ASSERT(cnt == 3, "drained %d frames, want 3", cnt);
    PASS();
}

static void test_ipc_publisher_lock_fail_closed(void) {
    TEST("ipc publisher lock: unopenable lock refuses create (M3)");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "lockfc");
    stale_test_unlink(channel);
    char lock_path[192];
    snprintf(lock_path, sizeof(lock_path), "/dev/shm/flowipc_%s_pub.lock",
             channel);
    unlink(lock_path);
    ASSERT(mkdir(lock_path, 0700) == 0, "mkdir lock path failed");
    IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    if (pub) ipc_channel_close(pub);
    rmdir(lock_path);
    ASSERT(pub == NULL, "publisher created segment without flock");
    /* After removing the obstruction, create works again. */
    pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "publisher open after lock cleanup failed");
    ipc_channel_close(pub);
    stale_test_unlink(channel);
    PASS();
}

static void test_shm_arena_permissions_0600(void) {
    TEST("shm arena: segment mode 0600 (M5)");
    char name[96];
    snprintf(name, sizeof(name), "test_arena_perm_%ld", (long)getpid());
    ShmArena* w = shm_arena_create_epoch(name, 2u, 65536, 7);
    ASSERT(w != NULL, "arena create failed");
    char path[160];
    snprintf(path, sizeof(path), "/dev/shm/%s", name);
    struct stat st;
    int rc = stat(path, &st);
    shm_arena_destroy(w, true);
    ASSERT(rc == 0, "stat arena segment failed");
    ASSERT((st.st_mode & 0777) == 0600, "arena mode %o, want 600",
           (unsigned)(st.st_mode & 0777));
    PASS();
}

typedef struct {
    IpcChannel* sub;
    _Atomic int stop;
    _Atomic long calls;
    _Atomic int errors;
} HealthHammer;

static void* health_hammer_fn(void* arg) {
    HealthHammer* hh = (HealthHammer*)arg;
    while (!atomic_load_explicit(&hh->stop, memory_order_acquire)) {
        IpcChannelHealth h;
        if (ipc_channel_get_health(hh->sub, &h) != 0)
            atomic_fetch_add_explicit(&hh->errors, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&hh->calls, 1, memory_order_relaxed);
    }
    return NULL;
}

/* M1 stress: health snapshots hammered from another thread while
 * the publisher is killed and restarted across generations; the
 * reconnect swap/unmap must never race a health read (also the
 * TSAN定向 workload). */
static void test_ipc_concurrent_health_restart_stress(void) {
    TEST("ipc stress: concurrent health + publisher restarts (M1)");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "stress");
    stale_test_unlink(channel);

    IpcChannel* sub = NULL;
    LocalCounter c; memset(&c, 0, sizeof(c));
    pthread_mutex_init(&c.m, NULL);
    HealthHammer hh; memset(&hh, 0, sizeof(hh));
    pthread_t hammer;
    int hammer_started = 0;
    pid_t kids[3] = {0, 0, 0};
    int ok = 1;

    for (int gen = 1; gen <= 3 && ok; gen++) {
        pid_t pid = fork();
        if (pid == 0) {
            IpcChannel* pub = NULL;
            for (int i = 0; i < 50 && !pub; i++) {
                pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
                if (!pub) usleep(100000);
            }
            if (!pub) _exit(2);
            for (int i = 0; i < 200; i++) {
                int v = gen;
                ipc_channel_publish(pub, "t/stress", "pub", &v, sizeof(v));
                usleep(50000);
            }
            _exit(0);
        }
        if (pid < 0) { ok = 0; break; }
        kids[gen - 1] = pid;
        if (!sub) {
            for (int i = 0; i < 50 && !sub; i++) {
                sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
                if (!sub) usleep(100000);
            }
            if (!sub) { ok = 0; break; }
            ipc_channel_subscribe(sub, local_counter_cb, &c);
            if (ipc_channel_start(sub) != 0) { ok = 0; break; }
            hh.sub = sub;
            if (pthread_create(&hammer, NULL, health_hammer_fn, &hh) == 0)
                hammer_started = 1;
        }
        int got = 0;
        for (int i = 0; i < 100 && !got; i++) {
            pthread_mutex_lock(&c.m);
            got = (c.last_val == gen);
            pthread_mutex_unlock(&c.m);
            if (!got) usleep(100000);
        }
        if (!got) ok = 0;
        if (gen < 3) {
            kill(pid, SIGKILL);
            int status = 0;
            waitpid(pid, &status, 0);
            kids[gen - 1] = 0;
            usleep(300000);  /* degraded window under health hammer */
        }
    }

    IpcChannelHealth h;
    int health_rc = sub ? ipc_channel_get_health(sub, &h) : -1;
    if (hammer_started) {
        atomic_store_explicit(&hh.stop, 1, memory_order_release);
        pthread_join(hammer, NULL);
    }
    long calls = atomic_load_explicit(&hh.calls, memory_order_relaxed);
    int errors = atomic_load_explicit(&hh.errors, memory_order_relaxed);
    if (sub) {
        ipc_channel_stop(sub);
        ipc_channel_close(sub);
    }
    for (int i = 0; i < 3; i++) {
        if (kids[i] > 0) {
            kill(kids[i], SIGKILL);
            int status = 0;
            waitpid(kids[i], &status, 0);
        }
    }
    stale_test_unlink(channel);
    ASSERT(ok, "a generation's message was not received");
    ASSERT(health_rc == 0, "final health failed");
    ASSERT(h.reconnect_count >= 2, "reconnects=%llu, want >=2",
           (unsigned long long)h.reconnect_count);
    ASSERT(!h.degraded, "still degraded after final heal");
    ASSERT(calls > 100, "health hammer only %ld calls", calls);
    ASSERT(errors == 0, "health hammer %d errors", errors);
    PASS();
}

/* ── R4 must-fix regressions ─────────────────────────────── */

static uint64_t r4_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

#if !defined(_WIN32)
static void test_ipc_name_depth_limits(void) {
    TEST("ipc limits: overlong name/depth rejected, max ok (H1)");
    char long_name[128];
    memset(long_name, 'a', 97);
    long_name[97] = '\0';
    ASSERT(ipc_channel_open(long_name, IPC_ROLE_PUBLISHER, 8) == NULL,
           "97-char name accepted (truncation collision)");
    ASSERT(ipc_channel_open("test_r4_depth", IPC_ROLE_PUBLISHER,
                            IPC_CHANNEL_MAX_QUEUE_DEPTH + 1) == NULL,
           "depth over cap accepted");
    ASSERT(ipc_channel_open("test_r4_depth", IPC_ROLE_PUBLISHER,
                            UINT32_MAX) == NULL,
           "huge depth accepted (OOM memset)");
    ASSERT(ipc_channel_open("bad/name", IPC_ROLE_PUBLISHER, 8) == NULL,
           "slash name accepted");
    /* R5: backslash is the Windows named-object namespace
     * separator; POSIX used to accept it and Windows silently
     * could not open. Both roles must reject explicitly. */
    ASSERT(ipc_channel_open("bad\\name", IPC_ROLE_PUBLISHER, 8) == NULL,
           "backslash name accepted (publisher)");
    ASSERT(ipc_channel_open("bad\\name", IPC_ROLE_SUBSCRIBER, 8) == NULL,
           "backslash name accepted (subscriber)");
    ASSERT(shm_arena_create_epoch("bad\\arena", 1, 4096, 1) == NULL,
           "backslash arena name accepted (create)");
    ASSERT(shm_arena_open_epoch("bad\\arena", 1) == NULL,
           "backslash arena name accepted (open)");
    /* R6: arena create/open share one name gate. Before R6
     * open only rejected backslash, so slash/control/overlong
     * names create refused could still be probed via open. */
    ASSERT(shm_arena_create_epoch("bad/arena", 1, 4096, 1) == NULL,
           "slash arena name accepted (create)");
    ASSERT(shm_arena_open_epoch("bad/arena", 1) == NULL,
           "slash arena name accepted (open)");
    ASSERT(shm_arena_open_epoch("/bad/arena", 1) == NULL,
           "inner-slash arena name accepted (open)");
    ASSERT(shm_arena_create_epoch("bad\x01arena", 1, 4096, 1) == NULL,
           "control-char arena name accepted (create)");
    ASSERT(shm_arena_open_epoch("bad\x01arena", 1) == NULL,
           "control-char arena name accepted (open)");
    ASSERT(shm_arena_open_epoch("/", 1) == NULL,
           "bare-slash arena name accepted (open)");
    {
        char arena_long[160];
        memset(arena_long, 'a', 127);
        arena_long[127] = '\0';  /* normalized 128: truncates */
        ASSERT(shm_arena_create_epoch(arena_long, 1, 4096, 1) == NULL,
               "overlong arena name accepted (create)");
        ASSERT(shm_arena_open_epoch(arena_long, 1) == NULL,
               "overlong arena name accepted (open)");
        /* Boundary: 126 chars (normalized 127) creates and
         * opens, with and without the leading slash. */
        memset(arena_long, 'a', 126);
        arena_long[126] = '\0';
        char suffix[32];
        snprintf(suffix, sizeof(suffix), "_r6_%ld", (long)getpid());
        memcpy(arena_long + 126 - strlen(suffix), suffix,
               strlen(suffix));
        ShmArena* aw = shm_arena_create_epoch(arena_long, 1, 4096, 7);
        ASSERT(aw != NULL, "boundary arena name refused (create)");
        char arena_slash[160];
        snprintf(arena_slash, sizeof(arena_slash), "/%s", arena_long);
        ShmArena* ar = shm_arena_open_epoch(arena_slash, 7);
        if (ar) shm_arena_destroy(ar, false);
        shm_arena_destroy(aw, true);
        ASSERT(ar != NULL, "leading-slash arena open refused");
    }
    ASSERT(ipc_channel_open("", IPC_ROLE_PUBLISHER, 8) == NULL,
           "empty name accepted");
    /* Boundary values must work: 96-char name, max depth. */
    char max_name[128];
    memset(max_name, 'b', IPC_CHANNEL_MAX_NAME_LEN);
    max_name[IPC_CHANNEL_MAX_NAME_LEN] = '\0';
    /* Unique-ish suffix inside the limit. */
    snprintf(max_name + IPC_CHANNEL_MAX_NAME_LEN - 12, 13, "_%ld",
             (long)getpid());
    stale_test_unlink(max_name);
    IpcChannel* pub = ipc_channel_open(max_name, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "96-char name refused");
    ipc_channel_close(pub);
    stale_test_unlink(max_name);
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "maxdepth");
    stale_test_unlink(channel);
    pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER,
                           IPC_CHANNEL_MAX_QUEUE_DEPTH);
    ASSERT(pub != NULL, "max depth refused");
    ipc_channel_close(pub);
    stale_test_unlink(channel);
    PASS();
}

static void test_ipc_health_bounded_hung_segment_lock(void) {
    TEST("ipc health bounded: hung segment lock (H2/G3)");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "hunglock");
    stale_test_unlink(channel);
    IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "publisher open failed");
    IpcChannel* sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
    ASSERT(sub != NULL, "subscriber open failed");
    LocalCounter c; memset(&c, 0, sizeof(c));
    pthread_mutex_init(&c.m, NULL);
    ipc_channel_subscribe(sub, local_counter_cb, &c);
    ASSERT(ipc_channel_start(sub) == 0, "subscriber start failed");
    int v = 1;
    ASSERT(ipc_channel_publish(pub, "t/hung", "pub", &v, sizeof(v)) == 0,
           "initial publish failed");

    /* Child process grabs the segment mutex and hangs holding it:
     * robust mutexes rescue a dead owner, not a hung one. */
    int pipefd[2];
    ASSERT(pipe(pipefd) == 0, "pipe failed");
    pid_t kid = fork();
    ASSERT(kid >= 0, "fork failed");
    if (kid == 0) {
        close(pipefd[0]);
        char name[160];
        snprintf(name, sizeof(name), "/%s_shm", channel);
        int fd = shm_open(name, O_RDWR, 0600);
        if (fd < 0) _exit(2);
        struct stat st;
        if (fstat(fd, &st) != 0) _exit(3);
        void* ptr = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE,
                         MAP_SHARED, fd, 0);
        if (ptr == MAP_FAILED) _exit(4);
        /* Segment mutex is the first header field. */
        if (pthread_mutex_lock((pthread_mutex_t*)ptr) != 0) _exit(5);
        char ready = 'R';
        if (write(pipefd[1], &ready, 1) != 1) _exit(6);
        for (;;) pause();
    }
    close(pipefd[1]);
    char ready = 0;
    ASSERT(read(pipefd[0], &ready, 1) == 1 && ready == 'R',
           "lock holder child did not grab segment mutex");
    close(pipefd[0]);

    uint64_t t0 = r4_now_ms();
    int pub_rc = ipc_channel_publish(pub, "t/hung", "pub", &v, sizeof(v));
    uint64_t pub_ms = r4_now_ms() - t0;
    IpcChannelHealth h;
    t0 = r4_now_ms();
    int health_rc = ipc_channel_get_health(pub, &h);
    uint64_t health_ms = r4_now_ms() - t0;
    /* Subscriber degraded is marked by the receive path hitting
     * the segment-lock timeout; poll briefly for the mark while
     * each individual health call stays bounded. */
    IpcChannelHealth hs;
    int sub_health_rc = -1;
    uint64_t sub_health_ms = 0;
    for (int i = 0; i < 40; i++) {
        t0 = r4_now_ms();
        sub_health_rc = ipc_channel_get_health(sub, &hs);
        sub_health_ms = r4_now_ms() - t0;
        if (sub_health_rc == 0 && hs.degraded) break;
        usleep(50000);
    }

    kill(kid, SIGKILL);
    int status = 0;
    waitpid(kid, &status, 0);

    /* Robust mutex: after the holder dies, publish recovers. */
    int recovered = 0;
    for (int i = 0; i < 50 && !recovered; i++) {
        recovered = ipc_channel_publish(pub, "t/hung", "pub", &v,
                                        sizeof(v)) == 0;
        if (!recovered) usleep(100000);
    }
    IpcChannelHealth h2;
    int health2_rc = ipc_channel_get_health(pub, &h2);
    ipc_channel_stop(sub);
    ipc_channel_close(sub);
    ipc_channel_close(pub);
    stale_test_unlink(channel);

    ASSERT(pub_rc != 0, "publish succeeded under hung segment lock");
    ASSERT(pub_ms < 1000, "publish blocked %llums under hung lock",
           (unsigned long long)pub_ms);
    ASSERT(health_rc == 0 && health_ms < 500,
           "publisher health blocked %llums", (unsigned long long)health_ms);
    ASSERT(h.degraded, "publisher health not degraded after lock timeout");
    ASSERT(h.publish_failure_count >= 1,
           "publish_failure_count=%llu",
           (unsigned long long)h.publish_failure_count);
    ASSERT(sub_health_rc == 0 && sub_health_ms < 500,
           "subscriber health blocked %llums",
           (unsigned long long)sub_health_ms);
    ASSERT(hs.degraded, "subscriber health not degraded under hung lock");
    ASSERT(recovered, "publish did not recover after lock holder died");
    ASSERT(health2_rc == 0 && !h2.degraded,
           "publisher still degraded after successful publish");
    PASS();
}

static void test_ipc_publisher_lock_bounded(void) {
    TEST("ipc publisher lock: held flock refuses bounded (G2)");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "lockbound");
    stale_test_unlink(channel);
    char lock_path[224];
    snprintf(lock_path, sizeof(lock_path), "/dev/shm/flowipc_%s_pub.lock",
             channel);
    int fd = open(lock_path, O_CREAT | O_RDWR, 0600);
    ASSERT(fd >= 0, "open lock file failed");
    ASSERT(flock(fd, LOCK_EX) == 0, "flock lock file failed");
    uint64_t t0 = r4_now_ms();
    IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    uint64_t elapsed = r4_now_ms() - t0;
    flock(fd, LOCK_UN);
    close(fd);
    if (pub) ipc_channel_close(pub);
    ASSERT(pub == NULL, "publisher created while flock held");
    ASSERT(elapsed < 3000, "publisher open blocked %llums on flock",
           (unsigned long long)elapsed);
    pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "publisher open after flock release failed");
    ipc_channel_close(pub);
    stale_test_unlink(channel);
    PASS();
}

typedef struct {
    IpcChannel* pub;
    _Atomic int successes;
    _Atomic int failures;
} R4PublishLoop;

static void* r4_publish_loop_fn(void* arg) {
    R4PublishLoop* pl = (R4PublishLoop*)arg;
    static uint8_t payload[8192];  /* > inline: arena path */
    memset(payload, 0x5a, sizeof(payload));
    for (;;) {
        if (ipc_channel_publish(pl->pub, "t/lifecycle", "pub", payload,
                                sizeof(payload)) == 0)
            atomic_fetch_add_explicit(&pl->successes, 1,
                                      memory_order_relaxed);
        else {
            atomic_fetch_add_explicit(&pl->failures, 1,
                                      memory_order_relaxed);
            break;
        }
    }
    return NULL;
}

static void test_ipc_lifecycle_close_concurrent(void) {
    TEST("ipc lifecycle: close vs publish/health, retain (G1)");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "lifecycle");
    stale_test_unlink(channel);
    IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "publisher open failed");
    ASSERT(ipc_channel_retain(pub) == pub, "retain failed");
    R4PublishLoop pl; memset(&pl, 0, sizeof(pl));
    pl.pub = pub;
    pthread_t th;
    ASSERT(pthread_create(&th, NULL, r4_publish_loop_fn, &pl) == 0,
           "publish thread create failed");
    usleep(150000);
    ipc_channel_close(pub);  /* drains in-flight arena publish */
    pthread_join(th, NULL);
    /* Tombstone semantics while our reference is held. */
    IpcChannelHealth h;
    ASSERT(ipc_channel_get_health(pub, &h) == 0 && h.degraded,
           "health after close not degraded");
    int v = 1;
    ASSERT(ipc_channel_publish(pub, "t/lifecycle", "pub", &v,
                               sizeof(v)) != 0,
           "publish after close succeeded");
    ASSERT(ipc_channel_retain(pub) == NULL, "retain after close succeeded");
    ipc_channel_close(pub);  /* second close: no-op */
    ipc_channel_release(pub);
    stale_test_unlink(channel);
    int successes = atomic_load_explicit(&pl.successes, memory_order_relaxed);
    int failures = atomic_load_explicit(&pl.failures, memory_order_relaxed);
    ASSERT(successes > 0, "no publish succeeded before close");
    ASSERT(failures == 1, "publish loop failures=%d, want exactly 1",
           failures);
    PASS();
}

static void* r4_stop_fn(void* arg) {
    ipc_channel_stop((IpcChannel*)arg);
    return NULL;
}

static void test_ipc_start_stop_state_machine(void) {
    TEST("ipc lifecycle: start/stop state machine");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "startstop");
    stale_test_unlink(channel);
    IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "publisher open failed");
    IpcChannel* sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
    ASSERT(sub != NULL, "subscriber open failed");
    LocalCounter c; memset(&c, 0, sizeof(c));
    pthread_mutex_init(&c.m, NULL);
    ipc_channel_subscribe(sub, local_counter_cb, &c);
    ASSERT(ipc_channel_start(sub) == 0, "start failed");
    ASSERT(ipc_channel_start(sub) == 0, "second start not idempotent");
    /* Concurrent stoppers: exactly one joins, the other waits. */
    pthread_t t1, t2;
    ASSERT(pthread_create(&t1, NULL, r4_stop_fn, sub) == 0, "stopper1");
    ASSERT(pthread_create(&t2, NULL, r4_stop_fn, sub) == 0, "stopper2");
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    ipc_channel_stop(sub);  /* already stopped: no-op */
    ASSERT(ipc_channel_start(sub) == 0, "restart after stop failed");
    int v = 7;
    ASSERT(ipc_channel_publish(pub, "t/startstop", "pub", &v,
                               sizeof(v)) == 0, "publish failed");
    int got = 0;
    for (int i = 0; i < 50 && !got; i++) {
        pthread_mutex_lock(&c.m);
        got = (c.count >= 1 && c.last_val == 7);
        pthread_mutex_unlock(&c.m);
        if (!got) usleep(100000);
    }
    ipc_channel_stop(sub);
    ipc_channel_close(sub);
    ipc_channel_close(pub);
    stale_test_unlink(channel);
    ASSERT(got, "message not received after restart");
    PASS();
}


/* R6: the main stopper's join must WARN, not just bystanders.
 * One stopper, callback sleeps 6s: stop blocks in join, and
 * stderr must carry the ~5s WARN naming the channel. Before
 * R6 this exact shape was silent (reviewer probe). */
typedef struct { _Atomic int entered; } R6SlowCb;
static void r6_slow_cb(const Message* msg, void* ud) {
    (void)msg;
    R6SlowCb* c = (R6SlowCb*)ud;
    atomic_store_explicit(&c->entered, 1, memory_order_release);
    for (int i = 0; i < 60; i++) usleep(100000);  /* 6s */
}
static void test_ipc_stop_join_warn_single_stopper(void) {
    TEST("ipc lifecycle: single stopper join WARN (R6)");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "joinwarn");
    stale_test_unlink(channel);
    IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    IpcChannel* sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
    ASSERT(pub != NULL && sub != NULL, "open failed");
    R6SlowCb c; atomic_init(&c.entered, 0);
    ipc_channel_subscribe(sub, r6_slow_cb, &c);
    ASSERT(ipc_channel_start(sub) == 0, "start failed");
    int v = 1;
    ASSERT(ipc_channel_publish(pub, "t/joinwarn", "pub", &v,
                               sizeof(v)) == 0, "publish failed");
    for (int i = 0; i < 50 &&
         !atomic_load_explicit(&c.entered, memory_order_acquire); i++)
        usleep(100000);
    ASSERT(atomic_load_explicit(&c.entered, memory_order_acquire),
           "callback never entered");
    int pipefd[2];
    ASSERT(pipe(pipefd) == 0, "pipe failed");
    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    dup2(pipefd[1], STDERR_FILENO);
    uint64_t t0 = r4_now_ms();
    ipc_channel_stop(sub);  /* single stopper: blocks in join */
    uint64_t elapsed_ms = r4_now_ms() - t0;
    fflush(stderr);
    dup2(saved, STDERR_FILENO);
    close(saved);
    close(pipefd[1]);
    char buf[1024] = {0};
    ssize_t n = read(pipefd[0], buf, sizeof(buf) - 1);
    close(pipefd[0]);
    if (n > 0) buf[n] = '\0';
    ipc_channel_close(sub);
    ipc_channel_close(pub);
    stale_test_unlink(channel);
    ASSERT(elapsed_ms >= 5000, "stop returned in %llums, join skipped",
           (unsigned long long)elapsed_ms);
    ASSERT(strstr(buf, "joining recv thread") != NULL,
           "no join WARN on stderr: '%s'", buf);
    ASSERT(strstr(buf, channel) != NULL,
           "join WARN does not name channel: '%s'", buf);
    PASS();
}


/* R8: double stopper WARN must fire once per interval, not
 * spam. The R7 250ms tolerance recomputed the next mark from
 * elapsed, so inside the tolerance window the 1ms-polling
 * bystander re-triggered every poll (~229 lines in the review
 * probe). Callback sleeps 7s, two stoppers: exactly one
 * bystander WARN and one join WARN. */
static int count_occurrences(const char* hay, const char* needle) {
    int n = 0;
    size_t len = strlen(needle);
    const char* p = hay;
    while ((p = strstr(p, needle)) != NULL) { n++; p += len; }
    return n;
}
typedef struct { _Atomic int entered; } R8SlowCb;
static void r8_slow_cb(const Message* msg, void* ud) {
    (void)msg;
    R8SlowCb* c = (R8SlowCb*)ud;
    atomic_store_explicit(&c->entered, 1, memory_order_release);
    for (int i = 0; i < 70; i++) usleep(100000);  /* 7s */
}
static void test_ipc_stop_warn_no_spam_double_stopper(void) {
    TEST("ipc lifecycle: double stopper WARN once (R8)");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "warnspam");
    stale_test_unlink(channel);
    IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    IpcChannel* sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
    ASSERT(pub != NULL && sub != NULL, "open failed");
    R8SlowCb c; atomic_init(&c.entered, 0);
    ipc_channel_subscribe(sub, r8_slow_cb, &c);
    ASSERT(ipc_channel_start(sub) == 0, "start failed");
    int v = 1;
    ASSERT(ipc_channel_publish(pub, "t/warnspam", "pub", &v,
                               sizeof(v)) == 0, "publish failed");
    for (int i = 0; i < 50 &&
         !atomic_load_explicit(&c.entered, memory_order_acquire); i++)
        usleep(100000);
    ASSERT(atomic_load_explicit(&c.entered, memory_order_acquire),
           "callback never entered");
    int pipefd[2];
    ASSERT(pipe(pipefd) == 0, "pipe failed");
    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    dup2(pipefd[1], STDERR_FILENO);
    pthread_t t1, t2;
    pthread_create(&t1, NULL, r4_stop_fn, sub);
    pthread_create(&t2, NULL, r4_stop_fn, sub);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    fflush(stderr);
    dup2(saved, STDERR_FILENO);
    close(saved);
    close(pipefd[1]);
    static char buf[65536];
    ssize_t total = 0, n;
    while ((n = read(pipefd[0], buf + total,
                     sizeof(buf) - 1 - (size_t)total)) > 0)
        total += n;
    close(pipefd[0]);
    buf[total > 0 ? total : 0] = '\0';
    ipc_channel_close(sub);
    ipc_channel_close(pub);
    stale_test_unlink(channel);
    int bystander = count_occurrences(buf, "concurrent stopper");
    int join = count_occurrences(buf, "joining recv thread");
    ASSERT(bystander == 1, "bystander WARN x%d, want exactly 1",
           bystander);
    ASSERT(join == 1, "join WARN x%d, want exactly 1", join);
    PASS();
}

/* R7: start racing close must never leave a running recv
 * thread behind close's stop+drain (double-axis gate: start
 * re-checks closing under the state lock). Either start wins
 * (close joins the thread) or close wins (start refuses);
 * both are legal, a crash/hang/leaked thread is not. */
typedef struct { IpcChannel* sub; _Atomic int rc; } R7StartRace;
static void* r7_start_fn(void* arg) {
    R7StartRace* r = (R7StartRace*)arg;
    atomic_store_explicit(&r->rc, ipc_channel_start(r->sub),
                          memory_order_release);
    return NULL;
}
static void test_ipc_start_close_race(void) {
    TEST("ipc lifecycle: start vs close race (R7)");
    char channel[96];
    stale_test_channel_name(channel, sizeof(channel), "startclose");
    stale_test_unlink(channel);
    IpcChannel* pub = ipc_channel_open(channel, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "publisher open failed");
    int started = 0, refused = 0;
    for (int i = 0; i < 200; i++) {
        IpcChannel* sub = ipc_channel_open(channel, IPC_ROLE_SUBSCRIBER, 8);
        ASSERT(sub != NULL, "subscriber open failed iter %d", i);
        ASSERT(ipc_channel_retain(sub) == sub, "retain failed");
        R7StartRace r; r.sub = sub; atomic_init(&r.rc, -999);
        pthread_t th;
        ASSERT(pthread_create(&th, NULL, r7_start_fn, &r) == 0,
               "starter create failed");
        ipc_channel_close(sub);
        pthread_join(th, NULL);
        int rc = atomic_load_explicit(&r.rc, memory_order_acquire);
        ASSERT(rc == 0 || rc == ERR_IO, "start rc=%d iter %d", rc, i);
        if (rc == 0) started++; else refused++;
        /* Tombstone: start after close must refuse. */
        ASSERT(ipc_channel_start(sub) == ERR_IO,
               "start after close succeeded iter %d", i);
        ipc_channel_release(sub);
    }
    ipc_channel_close(pub);
    stale_test_unlink(channel);
    printf("(started %d, refused %d) ", started, refused);
    PASS();
}

typedef struct {
    char name[96];
    uint64_t epoch;
    ShmArena* arena;
} R4ArenaCreator;

static void* r4_arena_create_fn(void* arg) {
    R4ArenaCreator* ac = (R4ArenaCreator*)arg;
    ac->arena = shm_arena_create_epoch(ac->name, 2u, 65536, ac->epoch);
    return NULL;
}

static void test_shm_arena_create_serialized_replace(void) {
    TEST("shm arena: serialized create, successor unlink guard (G4)");
    char name[96];
    snprintf(name, sizeof(name), "test_arena_r4_%ld", (long)getpid());
    ShmArena* a = shm_arena_create_epoch(name, 2u, 65536, 111);
    ASSERT(a != NULL, "arena A create failed");
    ShmArena* b = shm_arena_create_epoch(name, 2u, 65536, 222);
    ASSERT(b != NULL, "arena B replace failed");
    shm_arena_destroy(a, true);  /* must not unlink B's segment */
    ShmArena* opened = shm_arena_open_epoch(name, 222);
    ASSERT(opened != NULL, "successor arena unlinked by predecessor");
    shm_arena_destroy(opened, false);
    shm_arena_destroy(b, true);
    ASSERT(shm_arena_open_epoch(name, 222) == NULL,
           "arena still openable after owner unlink");

    /* Concurrent creators: all succeed serialized, exactly one
     * epoch is the live segment afterwards. */
    R4ArenaCreator creators[4];
    pthread_t threads[4];
    for (int i = 0; i < 4; i++) {
        memset(&creators[i], 0, sizeof(creators[i]));
        snprintf(creators[i].name, sizeof(creators[i].name), "%s", name);
        creators[i].epoch = (uint64_t)(1000 + i);
        ASSERT(pthread_create(&threads[i], NULL, r4_arena_create_fn,
                              &creators[i]) == 0, "creator thread");
    }
    for (int i = 0; i < 4; i++) pthread_join(threads[i], NULL);
    int created = 0, live = 0;
    for (int i = 0; i < 4; i++) {
        if (creators[i].arena) created++;
        ShmArena* o = shm_arena_open_epoch(name, creators[i].epoch);
        if (o) { live++; shm_arena_destroy(o, false); }
    }
    for (int i = 0; i < 4; i++)
        if (creators[i].arena) shm_arena_destroy(creators[i].arena, true);
    ASSERT(created == 4, "concurrent creators succeeded %d/4", created);
    ASSERT(live == 1, "live arena epochs=%d, want exactly 1", live);
    PASS();
}
#endif /* !_WIN32 */

static void test_transport_fallback_retry_recovers(void) {
    TEST("transport fallback: periodic IPC retry recovers");
    char topic[96];
    snprintf(topic, sizeof(topic), "test/fallback_retry_%ld", (long)getpid());
    char ch_name[128];
    snprintf(ch_name, sizeof(ch_name), "flow_test_fallback_retry_%ld",
             (long)getpid());
    stale_test_unlink(ch_name);

    MessageBus* bus = message_bus_create("t_fallback_retry");
    ASSERT(bus != NULL, "bus create failed");
    Transport* t = transport_create(bus, NULL, TRANSPORT_IPC);
    ASSERT(t != NULL, "transport create failed");
    LocalCounter c; memset(&c, 0, sizeof(c));
    pthread_mutex_init(&c.m, NULL);
    /* No publisher yet: subscribe retries 2s, then falls back. */
    ASSERT(transport_subscribe(t, topic, local_counter_cb, &c) == 0,
           "subscribe failed");
    TransportStats stats;
    transport_get_stats(t, &stats);
    ASSERT(stats.ipc_fallback_channels >= 1,
           "fallback not visible in stats (%u)", stats.ipc_fallback_channels);

    /* Publisher appears later: retry thread must recover IPC. */
    IpcChannel* pub = ipc_channel_open(ch_name, IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "publisher open failed");
    int recovered = 0;
    for (int i = 0; i < 60 && !recovered; i++) {
        transport_get_stats(t, &stats);
        recovered = (stats.ipc_fallback_channels == 0);
        if (!recovered) usleep(100000);
    }
    int v = 42;
    for (int i = 0; i < 30; i++) {
        ipc_channel_publish(pub, topic, "pub", &v, sizeof(v));
        usleep(100000);
        pthread_mutex_lock(&c.m); int cnt = c.count; pthread_mutex_unlock(&c.m);
        if (cnt >= 1) break;
    }
    pthread_mutex_lock(&c.m);
    int cnt = c.count, last = c.last_val;
    pthread_mutex_unlock(&c.m);
    ipc_channel_close(pub);
    transport_destroy(t);
    message_bus_destroy(bus);
    stale_test_unlink(ch_name);
    ASSERT(recovered, "fallback never recovered to IPC");
    ASSERT(cnt >= 1 && last == 42, "relayed payload cnt=%d last=%d", cnt, last);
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

static void test_transport_loan_abandon_paths_recycle(void) {
    TEST("transport abort/fault-drop/commit-fail recycle loan slots");
    MessageBus* bus = message_bus_create("test_tport_loan_abandon");
    Transport* t = transport_create(bus, NULL, TRANSPORT_LOCAL);
    ASSERT(t != NULL, "transport create");
    int failures = 0;
    /* 路径一：transport_loan_abort 循环 >4096 */
    for (int i = 0; i < 4200; i++) {
        TransportLoan loan;
        if (transport_loan_begin(t, 8192, &loan) != 0) failures++;
        else transport_loan_abort(t, &loan);
    }
    /* 路径二：fault-inject 丢弃循环 >4096（设计内重复路径） */
    fault_inject_init("t/faultloan:0", 0);
    for (int i = 0; i < 4200; i++) {
        TransportLoan loan;
        if (transport_loan_begin(t, 8192, &loan) != 0) { failures++; continue; }
        memset(loan.ptr, 'E', 8192);
        if (transport_loan_commit(t, "t/faultloan", NULL, &loan, 8192) != 0)
            failures++;
    }
    fault_inject_clear();
    /* 路径三：commit 失败放弃（未知 type_name）循环 >4096 */
    for (int i = 0; i < 4200; i++) {
        TransportLoan loan;
        if (transport_loan_begin(t, 8192, &loan) != 0) { failures++; continue; }
        memset(loan.ptr, 'F', 8192);
        if (transport_loan_commit(t, "t/badtype", "NoSuchTypeXYZ",
                                  &loan, 8192) == 0)
            failures++;
    }
    ASSERT(failures == 0, "12600 abandon cycles must not exhaust registry (%d)", failures);
    TransportLoan loan;
    ASSERT(transport_loan_begin(t, 8192, &loan) == 0,
           "begin still works after abandon cycles");
    transport_loan_abort(t, &loan);
    transport_destroy(t);
    message_bus_destroy(bus);
    PASS();
}

int main(void) {
    printf("\n╔════════════════════════════════════════════╗\n");
    printf("║  Bridge / Transport stack unit tests        ║\n");
    printf("╚════════════════════════════════════════════╝\n");

    printf("\n═══ Transport (LOCAL) ═══\n");
    test_transport_local_create();
    test_transport_local_pubsub();
    test_transport_stats();
    test_transport_unsubscribe();
    test_transport_loan_abandon_paths_recycle();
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
    test_dashboard_bridge_epoch_binding();
    test_dashboard_bridge_reassembly_crosstalk();
    test_dashboard_bridge_chunk_shape_seq();
    test_dashboard_bridge_nested_recv_once();
    test_dashboard_bridge_nested_cycle();
    test_ipc_nested_close_outer_refused();
    test_dashboard_bridge_close_drains_delivery();
    test_ipc_get_epoch_closing();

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
    test_ipc_draining_state_explicit();
    test_ipc_publisher_lock_fail_closed();
    test_shm_arena_permissions_0600();
    test_ipc_concurrent_health_restart_stress();
    test_ipc_name_depth_limits();
    test_ipc_health_bounded_hung_segment_lock();
    test_ipc_publisher_lock_bounded();
    test_ipc_lifecycle_close_concurrent();
    test_ipc_start_stop_state_machine();
    test_ipc_stop_join_warn_single_stopper();
    test_ipc_stop_warn_no_spam_double_stopper();
    test_ipc_start_close_race();
    test_shm_arena_create_serialized_replace();
    test_transport_fallback_retry_recovers();
#endif
    test_ipc_heartbeat_future_skew();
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
