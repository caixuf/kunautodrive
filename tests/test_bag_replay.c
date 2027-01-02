#include "bag.h"
#include "clock_service.h"
#include "error_codes.h"
#include "message_bus.h"
#include "transport.h"
#include "mcap_reader.h"
#include "mcap_writer.h"
#include "../src/core/record_snapshot.h"
#if defined(FLOWENGINE_USE_ZSTD)
#include <zstd.h>
#endif

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#if !defined(_WIN32)
#include <sys/wait.h>
#endif
#include <unistd.h>
#include <signal.h>
#include <sys/resource.h>
#if !defined(_WIN32)
#include <poll.h>
#include <errno.h>
#include <time.h>
#endif

#ifndef FLOWCTL_TEST_BIN
#define FLOWCTL_TEST_BIN "flowctl"
#endif

#define ARTIFACT_DIR "bag_replay_test_artifacts"
#if !defined(_WIN32)
/* 有界读/wait：子进程 hang 时超时杀掉并让用例 FAIL 点名，
 * 不让 ctest 60s Timeout 无栈无因（asan CI 实测 bag hang）。 */
static ssize_t read_timeout(int fd, void* buf, size_t len, int timeout_ms) {
    size_t got = 0;
    while (got < len) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr <= 0) return -1;
        ssize_t n = read(fd, (char*)buf + got, len - got);
        if (n <= 0) return n == 0 && got ? (ssize_t)got : -1;
        got += (size_t)n;
    }
    return (ssize_t)got;
}
static int waitpid_timeout(pid_t pid, int* status, int timeout_ms) {
    int waited = 0;
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid) return 0;
        if (r < 0) return -1;
        if (waited >= timeout_ms) {
            kill(pid, SIGKILL);
            waitpid(pid, status, 0);
            return -2;
        }
        usleep(10000);
        waited += 10;
    }
}
#endif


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

typedef struct {
    int values[16];
    int count;
} IntCollector;

typedef struct {
    pthread_mutex_t mutex;
    int count;
    int last_value;
} Counter;

typedef struct {
    volatile int* delivered_count;
    int stop_after;
} LoopStopCtx;

typedef struct {
    Transport* transport;
} ReplayTransportCtx;

static void cleanup_artifacts(void) {
    unlink(ARTIFACT_DIR "/window.bag");
    unlink(ARTIFACT_DIR "/loop.bag");
    unlink(ARTIFACT_DIR "/timing.bag");
    unlink(ARTIFACT_DIR "/ipc.bag");
    unlink(ARTIFACT_DIR "/nonmono.bag");
    unlink(ARTIFACT_DIR "/large.bag");
    unlink(ARTIFACT_DIR "/integrity.bag");
    unlink(ARTIFACT_DIR "/truncated.bag");
    unlink(ARTIFACT_DIR "/corrupt.bag");
    unlink(ARTIFACT_DIR "/roundtrip.mcap");
    unlink(ARTIFACT_DIR "/truncated.mcap");
    unlink(ARTIFACT_DIR "/empty.bag");
    unlink(ARTIFACT_DIR "/dropped.bag");
    unlink(ARTIFACT_DIR "/salvage.bag");
    unlink(ARTIFACT_DIR "/chunk.mcap");
    unlink(ARTIFACT_DIR "/legacy.mcap");
    unlink(ARTIFACT_DIR "/big.mcap");
    unlink(ARTIFACT_DIR "/conflict.bag");
    unlink(ARTIFACT_DIR "/downgrade.bag");
    unlink(ARTIFACT_DIR "/std.mcap");
    unlink(ARTIFACT_DIR "/r2.mcap");
    unlink(ARTIFACT_DIR "/check.bag");
    unlink(ARTIFACT_DIR "/strict.mcap");
    unlink(ARTIFACT_DIR "/midreg.mcap");
    unlink(ARTIFACT_DIR "/r6.mcap");
    unlink(ARTIFACT_DIR "/r7chunk.mcap");
    rmdir(ARTIFACT_DIR);
}

static void ensure_artifact_dir(void) {
    mkdir(ARTIFACT_DIR, 0755);
}

static void write_int_record(BagWriter* writer, const char* topic,
                             uint64_t ts_us, int value) {
    Message msg;
    memset(&msg, 0, sizeof(msg));
    snprintf(msg.topic, sizeof(msg.topic), "%s", topic);
    snprintf(msg.sender, sizeof(msg.sender), "test_writer");
    msg.timestamp_us = ts_us;
    msg.type = MSG_TYPE_PUBLISH;
    msg.type_id = 0x12345678u;
    msg.schema_version = 1;
    msg.endian_marker = 0x12;
    msg.data_size = sizeof(value);
    memcpy(msg.data, &value, sizeof(value));
    (void)bag_writer_write(writer, &msg);
}

static int collect_int_cb(const Message* msg, void* user_data) {
    IntCollector* collector = (IntCollector*)user_data;
    int value = 0;
    if (!msg || !collector || msg->data_size < sizeof(value)) return ERR_INVALID_PARAM;
    memcpy(&value, message_bus_message_data(msg), sizeof(value));
    if (collector->count < (int)(sizeof(collector->values) / sizeof(collector->values[0])))
        collector->values[collector->count] = value;
    collector->count++;
    return ERR_OK;
}

static int noop_publish_cb(const Message* msg, void* user_data) {
    (void)msg;
    (void)user_data;
    return ERR_OK;
}

static bool loop_stop_cb(void* user_data) {
    LoopStopCtx* stop = (LoopStopCtx*)user_data;
    return stop && stop->delivered_count && *stop->delivered_count >= stop->stop_after;
}

static void counter_cb(const Message* msg, void* user_data) {
    Counter* counter = (Counter*)user_data;
    int value = 0;
    if (msg->data_size >= sizeof(value))
        memcpy(&value, message_bus_message_data(msg), sizeof(value));
    pthread_mutex_lock(&counter->mutex);
    counter->count++;
    counter->last_value = value;
    pthread_mutex_unlock(&counter->mutex);
}

static int transport_publish_cb(const Message* msg, void* user_data) {
    ReplayTransportCtx* ctx = (ReplayTransportCtx*)user_data;
    if (!ctx || !ctx->transport) return ERR_INVALID_PARAM;
    return transport_publish(ctx->transport, msg->topic,
                             message_bus_message_data(msg), msg->data_size);
}

#if defined(_WIN32)
static int run_flowctl_capture(char* const argv[], char* output, size_t output_size) {
    char command[4096];
    size_t used = 0;
    command[0] = '\0';
    for (size_t i = 0; argv[i]; i++) {
        const char* arg = argv[i];
        size_t len = strlen(arg);
        if (used + len * 2 + 4 >= sizeof(command)) return -1;
        command[used++] = '"';
        memcpy(command + used, arg, len);
        used += len;
        command[used++] = '"';
        command[used++] = ' ';
    }
    if (used + 5 >= sizeof(command)) return -1;
    memcpy(command + used, "2>&1", 5);

    FILE* stream = _popen(command, "r");
    if (!stream) return -1;
    size_t read_total = 0;
    while (read_total + 1 < output_size) {
        size_t nread = fread(output + read_total, 1,
                             output_size - read_total - 1, stream);
        read_total += nread;
        if (nread == 0) break;
    }
    output[read_total] = '\0';
    return _pclose(stream);
}
#else
static int run_flowctl_capture(char* const argv[], char* output, size_t output_size) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        execv(FLOWCTL_TEST_BIN, argv);
        _exit(127);
    }

    close(pipefd[1]);
    size_t used = 0;
    for (;;) {
        if (used + 1 >= output_size) break;
        struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN };
        if (poll(&pfd, 1, 15000) <= 0) break;
        ssize_t nread = read(pipefd[0], output + used,
                             output_size - used - 1);
        if (nread <= 0) break;
        used += (size_t)nread;
    }
    close(pipefd[0]);
    output[used] = '\0';

    int status = 0;
    if (waitpid_timeout(pid, &status, 15000) != 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}
#endif

static void test_replay_window_and_filter(void) {
    TEST("bag replay window + topic filter");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/window.bag";
    BagWriter* writer = bag_writer_open(path);
    ASSERT(writer != NULL, "open failed");
    write_int_record(writer, "t/keep", 1000000ULL, 1);
    write_int_record(writer, "t/skip", 1200000ULL, 2);
    write_int_record(writer, "t/keep", 1400000ULL, 3);
    write_int_record(writer, "t/keep", 2100000ULL, 4);
    bag_writer_close(writer);

    BagReader* reader = bag_reader_open(path);
    ASSERT(reader != NULL, "reader open failed");

    IntCollector collector = {0};
    BagReplayOptions options;
    memset(&options, 0, sizeof(options));
    options.publish_fn = collect_int_cb;
    options.publish_user_data = &collector;
    options.topic_filter = "t/keep";
    options.start_offset_us = 300000ULL;
    options.end_offset_us = 900000ULL;

    uint64_t played = 0;
    ASSERT(bag_reader_play_with_options(reader, &options, &played) == ERR_OK,
           "advanced replay failed");
    ASSERT(played == 1, "expected 1 replayed message, got %llu",
           (unsigned long long)played);
    ASSERT(collector.count == 1 && collector.values[0] == 3,
           "unexpected replay payload sequence");
    bag_reader_close(reader);
    PASS();
}

static void test_replay_loop_order(void) {
    TEST("bag replay loop preserves equal-ts order");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/loop.bag";
    BagWriter* writer = bag_writer_open(path);
    ASSERT(writer != NULL, "open failed");
    write_int_record(writer, "t/order", 1000000ULL, 10);
    write_int_record(writer, "t/order", 1000000ULL, 11);
    write_int_record(writer, "t/order", 2000000ULL, 12);
    bag_writer_close(writer);

    BagReader* reader = bag_reader_open(path);
    ASSERT(reader != NULL, "reader open failed");

    IntCollector collector = {0};
    LoopStopCtx stop = { .delivered_count = &collector.count, .stop_after = 5 };
    BagReplayOptions options;
    memset(&options, 0, sizeof(options));
    options.publish_fn = collect_int_cb;
    options.publish_user_data = &collector;
    options.loop = true;
    options.should_stop = loop_stop_cb;
    options.should_stop_user_data = &stop;

    uint64_t played = 0;
    int rc = bag_reader_play_with_options(reader, &options, &played);
    ASSERT(rc == ERR_OK, "loop replay failed rc=%d", rc);
    ASSERT(played == 5, "expected 5 looped messages, got %llu",
           (unsigned long long)played);
    ASSERT(collector.values[0] == 10 && collector.values[1] == 11 &&
           collector.values[2] == 12 && collector.values[3] == 10 &&
           collector.values[4] == 11,
           "equal-timestamp order was not deterministic");
    bag_reader_close(reader);
    PASS();
}

static void test_replay_rate_timing(void) {
    TEST("bag replay rate scales wall timing");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/timing.bag";
    BagWriter* writer = bag_writer_open(path);
    ASSERT(writer != NULL, "open failed");
    write_int_record(writer, "t/timing", 1000000ULL, 1);
    write_int_record(writer, "t/timing", 1160000ULL, 2);
    bag_writer_close(writer);

    BagReader* reader = bag_reader_open(path);
    ASSERT(reader != NULL, "reader open failed");

    BagReplayOptions options;
    memset(&options, 0, sizeof(options));
    options.publish_fn = noop_publish_cb;
    options.speed = 2.0;

    uint64_t start = clock_now_monotonic_wall_us();
    uint64_t played = 0;
    int rc = bag_reader_play_with_options(reader, &options, &played);
    ASSERT(rc == ERR_OK, "timed replay failed rc=%d", rc);
    uint64_t elapsed = clock_now_monotonic_wall_us() - start;
    ASSERT(played == 2, "expected 2 messages, got %llu", (unsigned long long)played);
    ASSERT(elapsed >= 50000ULL && elapsed <= 220000ULL,
           "expected ~80ms/2 replay delay, got %llu us",
           (unsigned long long)elapsed);
    bag_reader_close(reader);
    PASS();
}

static void test_replay_nonmonotonic_ts(void) {
    TEST("bag replay does not stall on backward timestamps");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/nonmono.bag";
    BagWriter* writer = bag_writer_open(path);
    ASSERT(writer != NULL, "open failed");
    /* 模拟多线程录制产生的轻微倒挂时间戳（实车 bag 有数百处 up to ~300us 倒挂）。
     * 旧实现 uint64 直接相减 ts-prev 在倒挂时下溢成 ~584 年 → sleep 近似永久，
     * 1× 回放冻结。这里倒挂 100us，回放必须快速完成而非下溢卡死。 */
    write_int_record(writer, "t/nonmono", 1000000ULL, 1);
    write_int_record(writer, "t/nonmono", 999900ULL, 2);   /* 倒挂 100us */
    write_int_record(writer, "t/nonmono", 1100000ULL, 3);
    bag_writer_close(writer);

    BagReader* reader = bag_reader_open(path);
    ASSERT(reader != NULL, "reader open failed");

    IntCollector collector = {0};
    BagReplayOptions options;
    memset(&options, 0, sizeof(options));
    options.publish_fn = collect_int_cb;
    options.publish_user_data = &collector;
    options.speed = 1.0;

    uint64_t start = clock_now_monotonic_wall_us();
    uint64_t played = 0;
    int rc = bag_reader_play_with_options(reader, &options, &played);
    ASSERT(rc == ERR_OK, "nonmonotonic replay failed rc=%d", rc);
    uint64_t elapsed = clock_now_monotonic_wall_us() - start;
    ASSERT(played == 3, "expected 3 messages, got %llu", (unsigned long long)played);
    ASSERT(elapsed < 200000ULL,
           "backward ts must not underflow sleep (elapsed %llu us)",
           (unsigned long long)elapsed);
    bag_reader_close(reader);
    PASS();
}

static void test_replay_ipc_transport_boundary(void) {
    TEST("bag replay injects through transport IPC");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/ipc.bag";
    BagWriter* writer = bag_writer_open(path);
    ASSERT(writer != NULL, "open failed");
    write_int_record(writer, "ipc/replay", 1000000ULL, 7);
    write_int_record(writer, "ipc/replay", 1100000ULL, 8);
    bag_writer_close(writer);

    MessageBus* pub_bus = message_bus_create("bag_replay_pub");
    ASSERT(pub_bus != NULL, "pub bus create failed");
    Transport* pub_transport = transport_create(pub_bus, NULL, TRANSPORT_IPC);
    ASSERT(pub_transport != NULL, "pub transport create failed");
    ASSERT(transport_start(pub_transport) == 0, "pub transport start failed");
    ASSERT(transport_advertise(pub_transport, "ipc/replay", 0) == 0,
           "pub advertise failed");

#if defined(_WIN32)
    MessageBus* sub_bus = message_bus_create("bag_replay_sub");
    Transport* sub_transport = sub_bus
        ? transport_create(sub_bus, NULL, TRANSPORT_IPC) : NULL;
    Counter counter = { .mutex = PTHREAD_MUTEX_INITIALIZER };
    ASSERT(sub_bus && sub_transport, "subscriber transport create failed");
    ASSERT(transport_start(sub_transport) == 0, "subscriber transport start failed");
    ASSERT(transport_subscribe(sub_transport, "ipc/replay", counter_cb, &counter) == 0,
           "subscriber transport subscribe failed");

    BagReader* reader = bag_reader_open(path);
    ASSERT(reader != NULL, "reader open failed");
    ReplayTransportCtx ctx = { .transport = pub_transport };
    BagReplayOptions options;
    memset(&options, 0, sizeof(options));
    options.publish_fn = transport_publish_cb;
    options.publish_user_data = &ctx;

    uint64_t played = 0;
    int rc = bag_reader_play_with_options(reader, &options, &played);
    ASSERT(rc == ERR_OK, "IPC replay failed rc=%d", rc);
    ASSERT(played == 2, "expected 2 IPC replayed messages, got %llu",
           (unsigned long long)played);
    bag_reader_close(reader);

    for (int i = 0; i < 20; i++) {
        pthread_mutex_lock(&counter.mutex);
        int delivered = counter.count;
        pthread_mutex_unlock(&counter.mutex);
        if (delivered >= 2) break;
        usleep(50000);
    }
    pthread_mutex_lock(&counter.mutex);
    int delivered = counter.count;
    int last_value = counter.last_value;
    pthread_mutex_unlock(&counter.mutex);
    ASSERT(delivered == 2,
           "subscriber saw count=%d last=%d", delivered, last_value);
    transport_destroy(sub_transport);
    message_bus_destroy(sub_bus);
#else
    int ready_pipe[2];
    int result_pipe[2];
    ASSERT(pipe(ready_pipe) == 0, "ready pipe failed");
    ASSERT(pipe(result_pipe) == 0, "result pipe failed");

    pid_t pid = fork();
    ASSERT(pid >= 0, "fork failed");
    if (pid == 0) {
        close(ready_pipe[0]);
        close(result_pipe[0]);

        MessageBus* sub_bus = message_bus_create("bag_replay_sub");
        Transport* sub_transport = sub_bus ? transport_create(sub_bus, NULL, TRANSPORT_IPC) : NULL;
        Counter counter = { .mutex = PTHREAD_MUTEX_INITIALIZER };
        if (!sub_bus || !sub_transport || transport_start(sub_transport) != 0 ||
            transport_subscribe(sub_transport, "ipc/replay", counter_cb, &counter) != 0) {
            int fail = -1;
            write(result_pipe[1], &fail, sizeof(fail));
            _exit(2);
        }

        char ready = 1;
        write(ready_pipe[1], &ready, sizeof(ready));
        close(ready_pipe[1]);

        for (int i = 0; i < 20; i++) {
            usleep(50000);
            pthread_mutex_lock(&counter.mutex);
            int done = counter.count;
            pthread_mutex_unlock(&counter.mutex);
            if (done >= 2) break;
        }

        int result[2];
        pthread_mutex_lock(&counter.mutex);
        result[0] = counter.count;
        result[1] = counter.last_value;
        pthread_mutex_unlock(&counter.mutex);
        write(result_pipe[1], result, sizeof(result));
        close(result_pipe[1]);
        transport_destroy(sub_transport);
        message_bus_destroy(sub_bus);
        _exit(0);
    }

    close(ready_pipe[1]);
    close(result_pipe[1]);
    char ready = 0;
    ASSERT(read_timeout(ready_pipe[0], &ready, sizeof(ready), 15000) == (ssize_t)sizeof(ready) && ready == 1,
           "child subscriber not ready");
    close(ready_pipe[0]);

    BagReader* reader = bag_reader_open(path);
    ASSERT(reader != NULL, "reader open failed");
    ReplayTransportCtx ctx = { .transport = pub_transport };
    BagReplayOptions options;
    memset(&options, 0, sizeof(options));
    options.publish_fn = transport_publish_cb;
    options.publish_user_data = &ctx;

    uint64_t played = 0;
    int rc = bag_reader_play_with_options(reader, &options, &played);
    ASSERT(rc == ERR_OK, "IPC replay failed rc=%d", rc);
    ASSERT(played == 2, "expected 2 IPC replayed messages, got %llu",
           (unsigned long long)played);
    bag_reader_close(reader);

    int result[2] = {0, 0};
    ASSERT(read_timeout(result_pipe[0], result, sizeof(result), 15000) == (ssize_t)sizeof(result),
           "failed to read child result");
    close(result_pipe[0]);
    int status = 0;
    ASSERT(waitpid_timeout(pid, &status, 15000) == 0, "child subscriber wait timeout");
    ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
           "child subscriber exit=%d", WEXITSTATUS(status));
    ASSERT(result[0] == 2,
           "subscriber saw count=%d last=%d", result[0], result[1]);
#endif

    transport_destroy(pub_transport);
    message_bus_destroy(pub_bus);
    PASS();
}

static void test_flowctl_play_validation(void) {
    TEST("flowctl bag play validates arguments");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/window.bag";
    char output[2048];

    char* bad_window_argv[] = {
        FLOWCTL_TEST_BIN,
        "bag",
        "play",
        (char*)path,
        "--start", "2.0",
        "--end", "1.0",
        NULL
    };
    int rc = run_flowctl_capture(bad_window_argv, output, sizeof(output));
    ASSERT(rc != 0, "expected flowctl validation failure");
    ASSERT(strstr(output, "--end must be >= --start") != NULL,
           "missing end/start validation message: %s", output);

    char* attach_argv[] = {
        FLOWCTL_TEST_BIN,
        "bag",
        "play",
        (char*)path,
        "--attach",
        NULL
    };
    rc = run_flowctl_capture(attach_argv, output, sizeof(output));
    ASSERT(rc != 0, "expected attach mode to fail");
    ASSERT(strstr(output, "already-running pipeline is unsupported") != NULL,
           "missing unsupported attach message: %s", output);
    PASS();
}

typedef struct {
    uint32_t expected_size;
    int seen;
    int mismatch;
} LargePayloadCheck;

static int check_large_payload_cb(const Message* msg, void* user_data) {
    LargePayloadCheck* check = (LargePayloadCheck*)user_data;
    if (!msg || msg->data_size != check->expected_size) {
        check->mismatch = 1;
        return ERR_INVALID_PARAM;
    }
    const uint8_t* data = (const uint8_t*)message_bus_message_data(msg);
    if (!data) {
        check->mismatch = 1;
        return ERR_INVALID_PARAM;
    }
    for (uint32_t i = 0; i < check->expected_size; i++) {
        if (data[i] != (uint8_t)('A' + (i % 26))) {
            check->mismatch = 1;
            return ERR_INVALID_PARAM;
        }
    }
    check->seen++;
    return ERR_OK;
}

static void test_replay_large_payload(void) {
    TEST("bag replay >inline payload (Message.data shrink regression)");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/large.bag";
    const uint32_t size = 10000;
    uint8_t* payload = (uint8_t*)malloc(size);
    ASSERT(payload != NULL, "alloc failed");
    for (uint32_t i = 0; i < size; i++) payload[i] = (uint8_t)('A' + (i % 26));

    BagWriter* writer = bag_writer_open(path);
    ASSERT(writer != NULL, "open failed");
    Message msg;
    memset(&msg, 0, sizeof(msg));
    snprintf(msg.topic, sizeof(msg.topic), "t/large");
    snprintf(msg.sender, sizeof(msg.sender), "test_writer");
    msg.timestamp_us = 1000000ULL;
    msg.type = MSG_TYPE_PUBLISH;
    msg.data_size = size;
    msg.payload_kind = MSG_PAYLOAD_LOANED;
    msg._loaned_data = payload;
    ASSERT(bag_writer_write(writer, &msg) == 0, "write failed");
    bag_writer_close(writer);
    free(payload);

    BagReader* reader = bag_reader_open(path);
    ASSERT(reader != NULL, "reader open failed");
    LargePayloadCheck check = {size, 0, 0};
    BagReplayOptions options;
    memset(&options, 0, sizeof(options));
    options.publish_fn = check_large_payload_cb;
    options.publish_user_data = &check;
    uint64_t played = 0;
    ASSERT(bag_reader_play_with_options(reader, &options, &played) == ERR_OK,
           "large replay failed");
    ASSERT(played == 1 && check.seen == 1 && !check.mismatch,
           "large payload mismatch: played=%llu seen=%d mismatch=%d",
           (unsigned long long)played, check.seen, check.mismatch);
    bag_reader_close(reader);
    PASS();
}


/* ── ⑧ 记录完整性契约 ─────────────────────────────────────── */

static void write_typed_record(BagWriter* writer, const char* topic,
                               uint64_t ts_us, int value,
                               uint32_t type_id, uint32_t schema_hash,
                               uint8_t schema_ver) {
    Message msg;
    memset(&msg, 0, sizeof(msg));
    snprintf(msg.topic, sizeof(msg.topic), "%s", topic);
    snprintf(msg.sender, sizeof(msg.sender), "test_writer");
    msg.timestamp_us = ts_us;
    msg.type = MSG_TYPE_PUBLISH;
    msg.type_id = type_id;
    msg.schema_hash = schema_hash;
    msg.schema_version = schema_ver;
    msg.endian_marker = 0x12;
    msg.data_size = sizeof(value);
    memcpy(msg.data, &value, sizeof(value));
    ASSERT(bag_writer_write(writer, &msg) == 0, "typed write failed");
}

static long file_size_of(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 ? (long)st.st_size : -1;
}

static int copy_prefix(const char* src, const char* dst, long bytes) {
    FILE* in = fopen(src, "rb");
    FILE* out = fopen(dst, "wb");
    if (!in || !out) { if (in) fclose(in); if (out) fclose(out); return -1; }
    char buf[4096];
    long left = bytes;
    while (left > 0) {
        size_t want = left > (long)sizeof(buf) ? sizeof(buf) : (size_t)left;
        size_t got = fread(buf, 1, want, in);
        if (got == 0 || fwrite(buf, 1, got, out) != got) {
            fclose(in); fclose(out); return -1;
        }
        left -= (long)got;
    }
    fclose(in);
    return fclose(out);
}

static void test_index_roundtrip_and_counts(void) {
    TEST("bag v5 index fields + enqueued/written/played agree");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/integrity.bag";
    BagWriter* writer = bag_writer_open(path);
    ASSERT(writer != NULL, "open failed");
    write_typed_record(writer, "t/alpha", 1000000ULL, 1, 0xAAAA0001u, 0x11112222u, 3);
    write_typed_record(writer, "t/beta",  1100000ULL, 2, 0xBBBB0002u, 0x33334444u, 5);
    write_typed_record(writer, "t/alpha", 1200000ULL, 3, 0xAAAA0001u, 0x11112222u, 3);
    BagWriterStats stats;
    ASSERT(bag_writer_close_with_stats(writer, &stats) == ERR_OK,
           "close must report success only when fully written");
    ASSERT(stats.enqueued == 3 && stats.written == 3 && stats.dropped == 0,
           "counts enqueued=%llu written=%llu dropped=%llu",
           (unsigned long long)stats.enqueued,
           (unsigned long long)stats.written,
           (unsigned long long)stats.dropped);

    BagReader* reader = bag_reader_open(path);
    ASSERT(reader != NULL, "reader open failed (v5 CRC/index validation)");
    BagIndexInfo alpha, beta;
    ASSERT(bag_reader_get_index_entry(reader, "t/alpha", &alpha) == ERR_OK,
           "alpha index missing");
    ASSERT(bag_reader_get_index_entry(reader, "t/beta", &beta) == ERR_OK,
           "beta index missing");
    ASSERT(strcmp(alpha.topic, "t/alpha") == 0 && alpha.count == 2 &&
           alpha.type_id == 0xAAAA0001u && alpha.schema_hash == 0x11112222u &&
           alpha.schema_version == 3,
           "alpha index fields misaligned: count=%llu type=0x%x hash=0x%x ver=%u",
           (unsigned long long)alpha.count, alpha.type_id,
           alpha.schema_hash, alpha.schema_version);
    ASSERT(beta.count == 1 && beta.type_id == 0xBBBB0002u &&
           beta.schema_hash == 0x33334444u && beta.schema_version == 5,
           "beta index fields misaligned");
    ASSERT(alpha.first_offset == 64 && beta.first_offset > alpha.first_offset &&
           alpha.last_offset > beta.first_offset &&
           beta.last_offset == beta.first_offset,
           "index offsets wrong: a[%llu,%llu] b[%llu,%llu]",
           (unsigned long long)alpha.first_offset,
           (unsigned long long)alpha.last_offset,
           (unsigned long long)beta.first_offset,
           (unsigned long long)beta.last_offset);
    uint32_t type_id = 0, schema_hash = 0;
    uint8_t schema_ver = 0;
    ASSERT(bag_reader_get_type_info_ex(reader, "t/beta", &type_id,
                                       &schema_hash, &schema_ver) == ERR_OK &&
           type_id == 0xBBBB0002u && schema_hash == 0x33334444u &&
           schema_ver == 5, "type_info_ex mismatch");

    BagReplayOptions options;
    memset(&options, 0, sizeof(options));
    options.publish_fn = noop_publish_cb;
    uint64_t played = 0;
    ASSERT(bag_reader_play_with_options(reader, &options, &played) == ERR_OK,
           "replay failed");
    ASSERT(played == stats.written,
           "three-way count mismatch: written=%llu played=%llu",
           (unsigned long long)stats.written, (unsigned long long)played);
    bag_reader_close(reader);
    PASS();
}

static void test_truncated_and_corrupt_bag_rejected(void) {
    TEST("truncated/corrupt bag rejected, not clean EOF");
    ensure_artifact_dir();
    const char* src = ARTIFACT_DIR "/integrity.bag";
    long size = file_size_of(src);
    ASSERT(size > 100, "source bag missing");

    /* 截掉索引尾巴 */
    const char* trunc_path = ARTIFACT_DIR "/truncated.bag";
    ASSERT(copy_prefix(src, trunc_path, size - 10) == 0, "copy failed");
    BagReader* reader = bag_reader_open(trunc_path);
    ASSERT(reader == NULL, "index-truncated bag must fail open");
    if (reader) bag_reader_close(reader);

    /* 记录区中截断（索引整体缺失） */
    ASSERT(copy_prefix(src, trunc_path, 90) == 0, "copy failed");
    reader = bag_reader_open(trunc_path);
    ASSERT(reader == NULL, "record-truncated bag must fail open");
    if (reader) bag_reader_close(reader);

    /* 索引字节翻转 -> CRC 不符 */
    const char* corrupt_path = ARTIFACT_DIR "/corrupt.bag";
    ASSERT(copy_prefix(src, corrupt_path, size) == 0, "copy failed");
    FILE* fp = fopen(corrupt_path, "r+b");
    ASSERT(fp != NULL, "open corrupt copy failed");
    ASSERT(fseek(fp, size - 6, SEEK_SET) == 0, "seek failed");
    int byte = fgetc(fp);
    ASSERT(byte != EOF && fseek(fp, size - 6, SEEK_SET) == 0, "read failed");
    ASSERT(fputc(byte ^ 0xFF, fp) != EOF, "flip failed");
    ASSERT(fclose(fp) == 0, "close failed");
    reader = bag_reader_open(corrupt_path);
    ASSERT(reader == NULL, "CRC-corrupt bag must fail open");
    if (reader) bag_reader_close(reader);
    PASS();
}

#if !defined(_WIN32)
static void test_write_failure_dev_full(void) {
    TEST("bag write failure (/dev/full) explicit, counts show loss");
    BagWriter* writer = bag_writer_open("/dev/full");
    if (!writer) { PASS(); return; }  /* open 期即失败也算显式失败 */
    static uint8_t payload[8192];
    memset(payload, 0x5A, sizeof(payload));
    Message msg;
    memset(&msg, 0, sizeof(msg));
    snprintf(msg.topic, sizeof(msg.topic), "t/full");
    snprintf(msg.sender, sizeof(msg.sender), "test_writer");
    msg.type = MSG_TYPE_PUBLISH;
    msg.data_size = sizeof(payload);
    msg.payload_kind = MSG_PAYLOAD_LOANED;
    msg._loaned_data = payload;
    int write_errors = 0;
    for (int i = 0; i < 200; i++) {
        msg.timestamp_us = 1000000ULL + (uint64_t)i * 1000ULL;
        if (bag_writer_write(writer, &msg) != 0) write_errors++;
    }
    BagWriterStats stats;
    int rc = bag_writer_close_with_stats(writer, &stats);
    ASSERT(rc != ERR_OK, "close to /dev/full must not report success");
    ASSERT(stats.written < stats.enqueued || stats.dropped > 0 ||
           write_errors > 0,
           "loss invisible: enqueued=%llu written=%llu dropped=%llu",
           (unsigned long long)stats.enqueued,
           (unsigned long long)stats.written,
           (unsigned long long)stats.dropped);
    PASS();
}
#endif

static void test_mcap_roundtrip_and_truncation(void) {
    TEST("mcap roundtrip counts + truncation is error not EOF");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/roundtrip.mcap";
    McapWriter* writer = mcap_writer_open(path, "x-json");
    ASSERT(writer != NULL, "mcap open failed");
    uint16_t ch = mcap_writer_register_channel(writer, "t/mcap", "T", "{}");
    ASSERT(ch >= 1, "channel register failed");
    for (int i = 0; i < 3; i++) {
        char json[32];
        int len = snprintf(json, sizeof(json), "{\"v\":%d}", i);
        ASSERT(mcap_writer_write_msg(writer, ch,
                                     1000000000ULL + (uint64_t)i * 1000000ULL,
                                     json, (uint32_t)len) == 0,
               "mcap write failed");
    }
    ASSERT(mcap_writer_close(&writer) == 0, "mcap close failed");

    McapReader* reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "mcap reader open failed");
    McapMessage msg;
    int count = 0, rc = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) {
        ASSERT(strcmp(msg.topic, "t/mcap") == 0, "topic mismatch");
        count++;
    }
    ASSERT(rc == 0, "clean mcap must end with EOF rc=0, got %d", rc);
    ASSERT(count == 3, "expected 3 mcap messages, got %d", count);
    mcap_reader_close(reader);

    /* 截掉 footer+尾 magic：next 必须报错，不许当播完 */
    long size = file_size_of(path);
    ASSERT(size > 40, "mcap file too small");
    const char* trunc_path = ARTIFACT_DIR "/truncated.mcap";
    ASSERT(copy_prefix(path, trunc_path, size - 20) == 0, "copy failed");
    reader = mcap_reader_open(trunc_path);
    if (reader) {
        int seen = 0;
        while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
        ASSERT(rc == -1,
               "truncated mcap must error (seen=%d rc=%d)", seen, rc);
        mcap_reader_close(reader);
    }
    PASS();
}

static int flip_byte_at(const char* path, long offset) {
    FILE* fp = fopen(path, "r+b");
    if (!fp) return -1;
    if (fseek(fp, offset, SEEK_SET) != 0) { fclose(fp); return -1; }
    int byte = fgetc(fp);
    if (byte == EOF || fseek(fp, offset, SEEK_SET) != 0 ||
        fputc(byte ^ 0xFF, fp) == EOF) { fclose(fp); return -1; }
    return fclose(fp);
}

static void test_empty_bag_roundtrip(void) {
    TEST("empty bag roundtrip plays 0 cleanly");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/empty.bag";
    BagWriter* writer = bag_writer_open(path);
    ASSERT(writer != NULL, "open failed");
    BagWriterStats stats;
    ASSERT(bag_writer_close_with_stats(writer, &stats) == ERR_OK &&
           stats.enqueued == 0 && stats.written == 0 && stats.dropped == 0,
           "empty close must succeed with zero counts");
    BagReader* reader = bag_reader_open(path);
    ASSERT(reader != NULL, "empty bag must open");
    uint64_t count = 99, dur = 99;
    ASSERT(bag_reader_info(reader, &count, &dur) == ERR_OK &&
           count == 0 && dur == 0, "empty info count=%llu",
           (unsigned long long)count);
    char topics[4][64];
    ASSERT(bag_reader_get_topics(reader, topics, 4, NULL) == 0,
           "empty topics must be 0");
    BagReplayOptions options;
    memset(&options, 0, sizeof(options));
    options.publish_fn = noop_publish_cb;
    uint64_t played = 99;
    ASSERT(bag_reader_play_with_options(reader, &options, &played) == ERR_OK &&
           played == 0, "empty play must be clean 0, played=%llu",
           (unsigned long long)played);
    bag_reader_close(reader);
    PASS();
}

static void test_payload_and_header_forgery_rejected(void) {
    TEST("payload flip / msg_count forge rejected at open");
    ensure_artifact_dir();
    const char* src = ARTIFACT_DIR "/integrity.bag";
    long size = file_size_of(src);
    ASSERT(size > 100, "source bag missing");
    const char* path = ARTIFACT_DIR "/corrupt.bag";

    /* payload 翻一字节（记录区 CRC 必须挡住） */
    ASSERT(copy_prefix(src, path, size) == 0, "copy failed");
    ASSERT(flip_byte_at(path, 64 + 30) == 0, "flip failed");
    BagReader* reader = bag_reader_open(path);
    ASSERT(reader == NULL, "payload-corrupt bag must fail open");
    if (reader) bag_reader_close(reader);

    /* header msg_count 伪造（header CRC + 索引计数相等双挡） */
    ASSERT(copy_prefix(src, path, size) == 0, "copy failed");
    ASSERT(flip_byte_at(path, 8) == 0, "flip failed");
    reader = bag_reader_open(path);
    ASSERT(reader == NULL, "msg_count-forged bag must fail open");
    if (reader) bag_reader_close(reader);

    /* 空文件不是 legacy */
    FILE* fp = fopen(path, "wb");
    ASSERT(fp != NULL && fclose(fp) == 0, "empty create failed");
    reader = bag_reader_open(path);
    ASSERT(reader == NULL, "empty file must fail open");
    if (reader) bag_reader_close(reader);
    PASS();
}

static void test_dropped_close_nonzero_salvage_readable(void) {
    TEST("dropped>0 close nonzero, salvage prefix readable+flagged");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/dropped.bag";
    BagWriter* writer = bag_writer_open(path);
    ASSERT(writer != NULL, "open failed");
    write_typed_record(writer, "t/keep", 1000000ULL, 7, 0x1111u, 0x2222u, 1);
    /* 超大消息 + 超长 topic：计 dropped，close 必须非零 */
    Message msg;
    memset(&msg, 0, sizeof(msg));
    snprintf(msg.topic, sizeof(msg.topic), "t/big");
    msg.timestamp_us = 1100000ULL;
    msg.data_size = MSG_BUS_MAX_DATA_SIZE + 1;
    ASSERT(bag_writer_write(writer, &msg) != 0, "oversize must be rejected");
    memset(msg.topic, 'x', sizeof(msg.topic));  /* 无 NUL 超长 */
    msg.data_size = 0;
    ASSERT(bag_writer_write(writer, &msg) != 0, "long topic must be rejected");
    BagWriterStats stats;
    int rc = bag_writer_close_with_stats(writer, &stats);
    ASSERT(rc != ERR_OK, "close with dropped>0 must not report success");
    ASSERT(stats.written == 1 && stats.dropped == 2,
           "counts written=%llu dropped=%llu",
           (unsigned long long)stats.written,
           (unsigned long long)stats.dropped);
    BagReader* reader = bag_reader_open(path);
    ASSERT(reader != NULL, "salvage prefix must be readable");
    uint32_t flags = 0;
    ASSERT(bag_reader_flags(reader, &flags) == ERR_OK &&
           (flags & BAG_FLAG_INCOMPLETE),
           "incomplete flag must be set, flags=0x%x", flags);
    uint64_t count = 0;
    ASSERT(bag_reader_info(reader, &count, NULL) == ERR_OK && count == 1,
           "salvage count=%llu", (unsigned long long)count);
    bag_reader_close(reader);
    PASS();
}

#if !defined(_WIN32)
static void test_write_error_salvage_prefix(void) {
    TEST("write error salvage: landed prefix readable, loss flagged");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/salvage.bag";
    struct rlimit old_lim;
    ASSERT(getrlimit(RLIMIT_FSIZE, &old_lim) == 0, "getrlimit failed");
    signal(SIGXFSZ, SIG_IGN);
    struct rlimit lim = old_lim;
    /* header 64 + 约 2 条 8KB 记录 + 索引空间；其余记录写爆上限 */
    lim.rlim_cur = 64 + 2 * 8300 + 4096;
    ASSERT(setrlimit(RLIMIT_FSIZE, &lim) == 0, "setrlimit failed");

    BagWriter* writer = bag_writer_open(path);
    ASSERT(writer != NULL, "open failed");
    static uint8_t payload[8192];
    memset(payload, 0xA5, sizeof(payload));
    Message msg;
    memset(&msg, 0, sizeof(msg));
    snprintf(msg.topic, sizeof(msg.topic), "t/salvage");
    snprintf(msg.sender, sizeof(msg.sender), "test_writer");
    msg.type = MSG_TYPE_PUBLISH;
    msg.data_size = sizeof(payload);
    msg.payload_kind = MSG_PAYLOAD_LOANED;
    msg._loaned_data = payload;
    for (int i = 0; i < 50; i++) {
        msg.timestamp_us = 1000000ULL + (uint64_t)i * 1000ULL;
        (void)bag_writer_write(writer, &msg);
    }
    BagWriterStats stats;
    int rc = bag_writer_close_with_stats(writer, &stats);
    ASSERT(setrlimit(RLIMIT_FSIZE, &old_lim) == 0, "restore rlimit failed");
    ASSERT(rc != ERR_OK, "close after write error must not report success");
    ASSERT(stats.written >= 1 && stats.written < stats.enqueued,
           "written=%llu enqueued=%llu",
           (unsigned long long)stats.written,
           (unsigned long long)stats.enqueued);
    BagReader* reader = bag_reader_open(path);
    ASSERT(reader != NULL, "salvage file must open (index cropped to prefix)");
    uint32_t flags = 0;
    ASSERT(bag_reader_flags(reader, &flags) == ERR_OK &&
           (flags & BAG_FLAG_INCOMPLETE), "salvage must be flagged");
    uint64_t count = 0;
    ASSERT(bag_reader_info(reader, &count, NULL) == ERR_OK &&
           count == stats.written,
           "salvage count=%llu written=%llu",
           (unsigned long long)count, (unsigned long long)stats.written);
    bag_reader_close(reader);
    PASS();
}
#endif

static int append_bytes(const char* path, const void* data, size_t len) {
    FILE* fp = fopen(path, "ab");
    if (!fp) return -1;
    int ok = fwrite(data, 1, len, fp) == len;
    return fclose(fp) == 0 && ok ? 0 : -1;
}

static void test_mcap_unsupported_and_trailing(void) {
    TEST("mcap chunk/unknown/trailing explicit error, std magic");
    ensure_artifact_dir();
    const char* src = ARTIFACT_DIR "/roundtrip.mcap";
    long size = file_size_of(src);
    ASSERT(size > 40, "source mcap missing");
    /* writer 写标准 magic */
    FILE* fp = fopen(src, "rb");
    ASSERT(fp != NULL, "open mcap failed");
    uint8_t magic[8];
    ASSERT(fread(magic, 1, 8, fp) == 8 && fclose(fp) == 0, "read magic");
    ASSERT(memcmp(magic, "\x89MCAP0\r\n", 8) == 0, "writer must use std magic");

    const char* path = ARTIFACT_DIR "/chunk.mcap";
    McapMessage msg;
    int rc = 0;

    /* 标准分帧手工文件：Header(profile+library) + 目标记录 + Footer */
    uint8_t header_rec[9 + 18] = {1, 18, 0, 0, 0, 0, 0, 0, 0,
                                  6, 0, 0, 0, 'x', '-', 'j', 's', 'o', 'n',
                                  4, 0, 0, 0, 't', 'e', 's', 't'};
    uint8_t footer[29] = {2, 20, 0, 0, 0, 0, 0, 0, 0};

    /* chunk-only：标准 writer 常态形态，不许干净 EOF 零消息 */
    fp = fopen(path, "wb");
    ASSERT(fp != NULL, "create chunk mcap failed");
    fwrite("\x89MCAP0\r\n", 1, 8, fp);
    fwrite(header_rec, 1, sizeof(header_rec), fp);
    uint8_t chunk_hdr[9] = {6, 4, 0, 0, 0, 0, 0, 0, 0};
    fwrite(chunk_hdr, 1, 9, fp);
    fwrite("junk", 1, 4, fp);
    fwrite(footer, 1, sizeof(footer), fp);
    fwrite("\x89MCAP0\r\n", 1, 8, fp);
    ASSERT(fclose(fp) == 0, "close chunk mcap failed");
    McapReader* reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "chunk mcap must open, error at next");
    rc = mcap_reader_next(reader, &msg);
    ASSERT(rc == -1, "chunk must error explicitly, rc=%d", rc);
    mcap_reader_close(reader);

    /* 未知 op 99：显式 -1，不静默丢帧 */
    fp = fopen(path, "wb");
    ASSERT(fp != NULL, "create unknown-op mcap failed");
    fwrite("\x89MCAP0\r\n", 1, 8, fp);
    fwrite(header_rec, 1, sizeof(header_rec), fp);
    uint8_t unk_hdr[9] = {99, 4, 0, 0, 0, 0, 0, 0, 0};
    fwrite(unk_hdr, 1, 9, fp);
    fwrite("junk", 1, 4, fp);
    fwrite(footer, 1, sizeof(footer), fp);
    fwrite("\x89MCAP0\r\n", 1, 8, fp);
    ASSERT(fclose(fp) == 0, "close unknown-op mcap failed");
    reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "unknown-op mcap must open, error at next");
    rc = mcap_reader_next(reader, &msg);
    ASSERT(rc == -1, "unknown op must error explicitly, rc=%d", rc);
    mcap_reader_close(reader);

    /* 尾随垃圾 */
    ASSERT(copy_prefix(src, path, size) == 0, "copy failed");
    ASSERT(append_bytes(path, "GARBAGE!", 8) == 0, "append failed");
    reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "reader open failed");
    int seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    ASSERT(rc == -1, "trailing garbage must error (seen=%d rc=%d)", seen, rc);
    mcap_reader_close(reader);
    PASS();
}

static void test_mcap_legacy_and_big_message(void) {
    TEST("mcap legacy private format readable + 64KB message");
    ensure_artifact_dir();
    /* 手工构造 legacy：旧 magic + u16 字符串 header/schema/channel */
    const char* path = ARTIFACT_DIR "/legacy.mcap";
    FILE* fp = fopen(path, "wb");
    ASSERT(fp != NULL, "create legacy failed");
    fwrite("\x89MCAP\r\n\x1a\n", 1, 8, fp);
    /* header: [7]"profile" + u32 len + "x-json" */
    uint8_t hdr[64]; size_t n = 0;
    hdr[n++] = 1;
    uint32_t hlen = 1 + 7 + 4 + 6;
    memcpy(hdr + n, &hlen, 4); n += 4;
    hdr[n++] = 7; memcpy(hdr + n, "profile", 7); n += 7;
    uint32_t plen = 6; memcpy(hdr + n, &plen, 4); n += 4;
    memcpy(hdr + n, "x-json", 6); n += 6;
    fwrite(hdr, 1, n, fp);
    /* schema id=1 name="T" enc="jsonschema" data="{}"（u16 串） */
    uint8_t sch[64]; n = 0;
    sch[n++] = 3;
    uint32_t slen = 2 + 2 + 1 + 2 + 10 + 4 + 2;
    memcpy(sch + n, &slen, 4); n += 4;
    uint16_t v16 = 1; memcpy(sch + n, &v16, 2); n += 2;
    v16 = 1; memcpy(sch + n, &v16, 2); n += 2; sch[n++] = 'T';
    v16 = 10; memcpy(sch + n, &v16, 2); n += 2;
    memcpy(sch + n, "jsonschema", 10); n += 10;
    uint32_t dlen = 2; memcpy(sch + n, &dlen, 4); n += 4;
    memcpy(sch + n, "{}", 2); n += 2;
    fwrite(sch, 1, n, fp);
    /* channel id=1 schema=1 topic="t/legacy" enc="j" meta=0（u16） */
    uint8_t chn[64]; n = 0;
    chn[n++] = 4;
    uint32_t clen = 2 + 2 + 2 + 8 + 2 + 1 + 2;
    memcpy(chn + n, &clen, 4); n += 4;
    v16 = 1; memcpy(chn + n, &v16, 2); n += 2;
    memcpy(chn + n, &v16, 2); n += 2;
    v16 = 8; memcpy(chn + n, &v16, 2); n += 2;
    memcpy(chn + n, "t/legacy", 8); n += 8;
    v16 = 1; memcpy(chn + n, &v16, 2); n += 2; chn[n++] = 'j';
    v16 = 0; memcpy(chn + n, &v16, 2); n += 2;
    fwrite(chn, 1, n, fp);
    /* message ch=1 seq=1 ts=1e9 data="{}" */
    uint8_t mrec[64]; n = 0;
    mrec[n++] = 5;
    uint32_t mlen = 22 + 2;
    memcpy(mrec + n, &mlen, 4); n += 4;
    v16 = 1; memcpy(mrec + n, &v16, 2); n += 2;
    uint32_t seq = 1; memcpy(mrec + n, &seq, 4); n += 4;
    uint64_t ts = 1000000000ULL;
    memcpy(mrec + n, &ts, 8); n += 8;
    memcpy(mrec + n, &ts, 8); n += 8;
    memcpy(mrec + n, "{}", 2); n += 2;
    fwrite(mrec, 1, n, fp);
    uint8_t footer[25] = {2, 20, 0, 0, 0};
    fwrite(footer, 1, 25, fp);
    fwrite("\x89MCAP\r\n\x1a\n", 1, 8, fp);
    ASSERT(fclose(fp) == 0, "close legacy failed");
    McapReader* reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "legacy mcap must open");
    McapMessage msg;
    ASSERT(mcap_reader_next(reader, &msg) == 1 &&
           strcmp(msg.topic, "t/legacy") == 0 && msg.data_len == 2,
           "legacy message mismatch");
    ASSERT(mcap_reader_next(reader, &msg) == 0, "legacy clean EOF");
    mcap_reader_close(reader);

    /* 64KB 满长消息：data 不越界写 NUL */
    const char* big = ARTIFACT_DIR "/big.mcap";
    McapWriter* writer = mcap_writer_open(big, "x-json");
    ASSERT(writer != NULL, "big open failed");
    uint16_t ch = mcap_writer_register_channel(writer, "t/big", "T", "{}");
    ASSERT(ch >= 1, "big channel failed");
    static char json[MCAP_READER_MAX_MSG_LEN];
    memset(json, 'a', sizeof(json));
    ASSERT(mcap_writer_write_msg(writer, ch, 1000000000ULL, json,
                                 sizeof(json)) == 0, "big write failed");
    ASSERT(mcap_writer_close(&writer) == 0, "big close failed");
    reader = mcap_reader_open(big);
    ASSERT(reader != NULL, "big reader failed");
    ASSERT(mcap_reader_next(reader, &msg) == 1 &&
           msg.data_len == MCAP_READER_MAX_MSG_LEN &&
           msg.data[0] == 'a' && msg.data[msg.data_len - 1] == 'a',
           "64KB message mismatch len=%u", msg.data_len);
    ASSERT(mcap_reader_next(reader, &msg) == 0, "big clean EOF");
    mcap_reader_close(reader);
    PASS();
}


static void test_index_overflow_partial_flagged(void) {
    TEST("index overflow: close nonzero, partial flag, count exact");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/dropped.bag";
    BagWriter* writer = bag_writer_open(path);
    ASSERT(writer != NULL, "open failed");
    for (int i = 0; i < 257; i++) {
        char topic[32];
        snprintf(topic, sizeof(topic), "t/%d", i);
        write_typed_record(writer, topic, 1000000ULL + (uint64_t)i,
                           i, 0x3333u, 0x4444u, 1);
    }
    BagWriterStats stats;
    int rc = bag_writer_close_with_stats(writer, &stats);
    ASSERT(rc != ERR_OK, "index overflow close must not report success");
    ASSERT(stats.written == 257 && stats.index_overflow_records == 1,
           "written=%llu overflow=%llu",
           (unsigned long long)stats.written,
           (unsigned long long)stats.index_overflow_records);
    BagReader* reader = bag_reader_open(path);
    ASSERT(reader != NULL, "partial-index bag must open");
    uint32_t flags = 0;
    ASSERT(bag_reader_flags(reader, &flags) == ERR_OK &&
           (flags & BAG_FLAG_INCOMPLETE) &&
           (flags & BAG_FLAG_INDEX_PARTIAL),
           "partial flags must be set, flags=0x%x", flags);
    uint64_t count = 0;
    ASSERT(bag_reader_info(reader, &count, NULL) == ERR_OK && count == 257,
           "count=%llu", (unsigned long long)count);
    /* partial 索引下 get_topics 全扫描：溢出的第 257 个 topic 不缺席 */
    static char topics[300][64];
    static uint64_t counts[300];
    int n = bag_reader_get_topics(reader, topics, 300, counts);
    ASSERT(n == 257, "partial get_topics must scan all, n=%d", n);
    int found_last = 0;
    for (int i = 0; i < n; i++)
        if (strcmp(topics[i], "t/256") == 0 && counts[i] == 1)
            found_last = 1;
    ASSERT(found_last, "overflow topic t/256 missing from get_topics");
    bag_reader_close(reader);
    PASS();
}


/* ── R3: 类型冲突 / 完整性等级 / MCAP 标准分帧 ─────────────── */

static void test_type_conflict_partial_roundtrip(void) {
    TEST("type-conflict partial bag readable, flagged, playable");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/conflict.bag";
    BagWriter* writer = bag_writer_open(path);
    ASSERT(writer != NULL, "open failed");
    /* 同 topic 中途换 type_id：writer 能写，reader 必须能读回 */
    write_typed_record(writer, "t/conflict", 1000000ULL, 1, 0xAAAAu, 0x1111u, 1);
    write_typed_record(writer, "t/conflict", 1100000ULL, 2, 0xBBBBu, 0x2222u, 2);
    write_typed_record(writer, "t/conflict", 1200000ULL, 3, 0xAAAAu, 0x1111u, 1);
    BagWriterStats stats;
    int rc = bag_writer_close_with_stats(writer, &stats);
    ASSERT(rc != ERR_OK, "conflict close must not report success");
    ASSERT(stats.written == 3 && stats.index_conflicts == 1,
           "written=%llu conflicts=%llu",
           (unsigned long long)stats.written,
           (unsigned long long)stats.index_conflicts);
    BagReader* reader = bag_reader_open(path);
    ASSERT(reader != NULL, "conflict partial bag must open");
    BagIntegrityLevel level = BAG_INTEGRITY_NONE;
    uint32_t flags = 0;
    ASSERT(bag_reader_integrity(reader, &level, &flags) == ERR_OK &&
           level == BAG_INTEGRITY_FULL_CRC &&
           (flags & BAG_FLAG_INCOMPLETE) &&
           (flags & BAG_FLAG_INDEX_PARTIAL),
           "level=%s flags=0x%x", bag_integrity_level_name(level), flags);
    uint64_t count = 0;
    ASSERT(bag_reader_info(reader, &count, NULL) == ERR_OK && count == 3,
           "count=%llu", (unsigned long long)count);
    char topics[4][64];
    uint64_t counts[4];
    int n = bag_reader_get_topics(reader, topics, 4, counts);
    ASSERT(n == 1 && strcmp(topics[0], "t/conflict") == 0 && counts[0] == 3,
           "get_topics n=%d count=%llu", n, (unsigned long long)counts[0]);
    /* 索引 type 只代表首条类型（明说口径） */
    uint32_t type_id = 0;
    uint8_t schema_ver = 0;
    ASSERT(bag_reader_get_type_info(reader, "t/conflict",
                                    &type_id, &schema_ver) == ERR_OK &&
           type_id == 0xAAAAu, "index type_id=0x%x", type_id);
    /* 全播 3 条（含冲突记录），不丢 */
    IntCollector collector = {0};
    BagReplayOptions options;
    memset(&options, 0, sizeof(options));
    options.publish_fn = collect_int_cb;
    options.publish_user_data = &collector;
    uint64_t played = 0;
    ASSERT(bag_reader_play_with_options(reader, &options, &played) == ERR_OK &&
           played == 3 && collector.count == 3,
           "played=%llu collected=%d",
           (unsigned long long)played, collector.count);
    bag_reader_close(reader);
    /* strict 拒绝 INCOMPLETE */
    reader = bag_reader_open_strict(path);
    ASSERT(reader == NULL, "strict must reject incomplete bag");
    if (reader) bag_reader_close(reader);
    PASS();
}

static int set_byte_at(const char* path, long offset, uint8_t value) {
    FILE* fp = fopen(path, "r+b");
    if (!fp) return -1;
    int ok = fseek(fp, offset, SEEK_SET) == 0 && fputc(value, fp) != EOF;
    return fclose(fp) == 0 && ok ? 0 : -1;
}

static void test_integrity_levels_and_strict(void) {
    TEST("integrity levels visible, downgrade flagged, strict gates");
    ensure_artifact_dir();
    const char* src = ARTIFACT_DIR "/integrity.bag";
    long size = file_size_of(src);
    ASSERT(size > 100, "source bag missing");
    const char* path = ARTIFACT_DIR "/downgrade.bag";

    /* 完好 v5：full-crc + strict 通过 */
    BagReader* reader = bag_reader_open_strict(src);
    ASSERT(reader != NULL, "strict must accept complete v5");
    BagIntegrityLevel level = BAG_INTEGRITY_NONE;
    uint32_t flags = 1;
    ASSERT(bag_reader_integrity(reader, &level, &flags) == ERR_OK &&
           level == BAG_INTEGRITY_FULL_CRC && flags == 0,
           "level=%s flags=0x%x", bag_integrity_level_name(level), flags);
    bag_reader_close(reader);

    /* 版本降级 v5->v4 + payload 翻字节：能开（v4 口径）但等级
     * 显形 index-crc-only，strict 拒绝——不许与完好 v5 同报 */
    ASSERT(copy_prefix(src, path, size) == 0, "copy failed");
    ASSERT(set_byte_at(path, 4, 4) == 0, "downgrade failed");
    ASSERT(flip_byte_at(path, 64 + 30) == 0, "flip failed");
    reader = bag_reader_open(path);
    ASSERT(reader != NULL, "v4-downgraded bag opens under v4 rules");
    ASSERT(bag_reader_integrity(reader, &level, &flags) == ERR_OK &&
           level == BAG_INTEGRITY_INDEX_CRC,
           "downgraded level must be index-crc-only, got %s",
           bag_integrity_level_name(level));
    bag_reader_close(reader);
    reader = bag_reader_open_strict(path);
    ASSERT(reader == NULL, "strict must reject downgraded bag");
    if (reader) bag_reader_close(reader);
    PASS();
}

static uint32_t test_crc32(const uint8_t* data, size_t len) {
    uint32_t crc = ~0u;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

static void test_index_semantic_forgery_rejected(void) {
    TEST("index count forgery w/ recomputed CRCs rejected at open");
    ensure_artifact_dir();
    const char* src = ARTIFACT_DIR "/integrity.bag";
    long size = file_size_of(src);
    ASSERT(size > 100, "source bag missing");
    const char* path = ARTIFACT_DIR "/downgrade.bag";
    ASSERT(copy_prefix(src, path, size) == 0, "copy failed");
    FILE* fp = fopen(path, "r+b");
    ASSERT(fp != NULL, "open failed");
    uint8_t* buf = (uint8_t*)malloc((size_t)size);
    ASSERT(buf && fread(buf, 1, (size_t)size, fp) == (size_t)size,
           "read failed");
    uint64_t index_offset;
    memcpy(&index_offset, buf + 24, 8);
    /* 首条索引 count 2->1（t/alpha），msg_count 同步 3->2，并重算
     * index_crc + header_crc：字节 CRC 全过，语义对账必须挡住 */
    uint64_t* entry_count = (uint64_t*)(buf + index_offset + 8 + 64);
    ASSERT(*entry_count == 2, "fixture entry count=%llu",
           (unsigned long long)*entry_count);
    *entry_count = 1;
    uint64_t* msg_count = (uint64_t*)(buf + 8);
    *msg_count = 2;
    uint32_t index_crc = test_crc32(buf + index_offset,
                                    (size_t)size - (size_t)index_offset - 4);
    memcpy(buf + size - 4, &index_crc, 4);
    memset(buf + 40, 0, 4);
    uint32_t header_crc = test_crc32(buf, 64);
    memcpy(buf + 40, &header_crc, 4);
    ASSERT(fseek(fp, 0, SEEK_SET) == 0 &&
           fwrite(buf, 1, (size_t)size, fp) == (size_t)size,
           "rewrite failed");
    free(buf);
    ASSERT(fclose(fp) == 0, "close failed");
    BagReader* reader = bag_reader_open(path);
    ASSERT(reader == NULL,
           "semantic index forgery must fail open despite valid CRCs");
    if (reader) bag_reader_close(reader);
    PASS();
}

static void test_mcap_standard_framing_and_crc(void) {
    TEST("mcap std u64 framing, data+summary CRC, R2 compat");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/std.mcap";
    McapWriter* writer = mcap_writer_open(path, "x-json");
    ASSERT(writer != NULL, "open failed");
    uint16_t ch = mcap_writer_register_channel(writer, "t/std", "T", "{}");
    ASSERT(ch >= 1, "channel failed");
    const char* payload = "{\"mark\":\"PAYLOADMARKER\"}";
    for (int i = 0; i < 3; i++)
        ASSERT(mcap_writer_write_msg(writer, ch,
                                     1000000000ULL + (uint64_t)i * 1000000ULL,
                                     payload, (uint32_t)strlen(payload)) == 0,
               "write failed");
    ASSERT(mcap_writer_close(&writer) == 0, "close failed");

    long size = file_size_of(path);
    ASSERT(size > 100, "std mcap too small");
    FILE* fp = fopen(path, "rb");
    ASSERT(fp != NULL, "reopen failed");
    uint8_t* buf = (uint8_t*)malloc((size_t)size);
    ASSERT(buf && fread(buf, 1, (size_t)size, fp) == (size_t)size &&
           fclose(fp) == 0, "read failed");
    /* 首记录 Header：op=1，u64 长度高 dword 必须为 0（标准分帧） */
    ASSERT(buf[8] == 1 && memcmp(buf + 13, "\0\0\0\0", 4) == 0,
           "first record not u64-framed");
    /* 扫描标准分帧：DataEnd 存在、footer summary_crc 非零 */
    int saw_data_end = 0;
    uint32_t summary_crc = 0;
    long pos = 8;
    while (pos + 9 <= size - 8) {
        uint8_t op = buf[pos];
        uint64_t len;
        memcpy(&len, buf + pos + 1, 8);
        ASSERT(pos + 9 + (long)len <= size - 8, "record overruns file");
        if (op == 15) saw_data_end = 1;
        if (op == 2) {
            ASSERT(len == 20, "footer len=%llu", (unsigned long long)len);
            memcpy(&summary_crc, buf + pos + 9 + 16, 4);
        }
        pos += 9 + (long)len;
    }
    ASSERT(pos == size - 8, "records must tile file exactly");
    ASSERT(saw_data_end, "DataEnd record missing");
    ASSERT(summary_crc != 0, "summary_crc must be computed, not zero");
    long marker = -1;
    for (long i = 0; i + 13 < size; i++)
        if (memcmp(buf + i, "PAYLOADMARKER", 13) == 0) { marker = i; break; }
    ASSERT(marker > 0, "payload marker missing");
    free(buf);

    /* 正常播完 + 完整性 full-crc */
    McapReader* reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "reader open failed");
    McapMessage msg;
    int rc, seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    ASSERT(rc == 0 && seen == 3, "seen=%d rc=%d", seen, rc);
    McapIntegrityLevel mlevel = MCAP_INTEGRITY_NONE;
    ASSERT(mcap_reader_integrity(reader, &mlevel) == 0 &&
           mlevel == MCAP_INTEGRITY_FULL,
           "integrity=%s", mcap_integrity_level_name(mlevel));
    mcap_reader_close(reader);

    /* payload 翻字节：data_section_crc 必须挡住（不再零完整性） */
    const char* corrupt = ARTIFACT_DIR "/r2.mcap";
    ASSERT(copy_prefix(path, corrupt, size) == 0, "copy failed");
    ASSERT(flip_byte_at(corrupt, marker) == 0, "flip failed");
    reader = mcap_reader_open(corrupt);
    ASSERT(reader != NULL, "corrupt reader open");
    seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    ASSERT(rc == -1, "payload flip must error via data CRC, rc=%d", rc);
    mcap_reader_close(reader);

    /* summary 区翻字节：summary_crc 必须挡住 */
    ASSERT(copy_prefix(path, corrupt, size) == 0, "copy failed");
    ASSERT(flip_byte_at(corrupt, size - 8 - 29 - 6) == 0, "flip failed");
    reader = mcap_reader_open(corrupt);
    ASSERT(reader != NULL, "summary-corrupt reader open");
    seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    ASSERT(rc == -1, "summary flip must error via summary CRC, rc=%d", rc);
    mcap_reader_close(reader);

    /* R2 私有形态（标准 magic + u32 分帧）只读兼容，等级 none */
    fp = fopen(corrupt, "wb");
    ASSERT(fp != NULL, "create r2 failed");
    fwrite("\x89MCAP0\r\n", 1, 8, fp);
    uint8_t rec[256];
    size_t n = 0;
    rec[n++] = 1;
    uint32_t hlen = 4 + 6 + 4 + 4;
    memcpy(rec + n, &hlen, 4); n += 4;
    uint32_t sl = 6; memcpy(rec + n, &sl, 4); n += 4;
    memcpy(rec + n, "x-json", 6); n += 6;
    sl = 4; memcpy(rec + n, &sl, 4); n += 4;
    memcpy(rec + n, "test", 4); n += 4;
    fwrite(rec, 1, n, fp);
    n = 0;
    rec[n++] = 4;
    uint32_t clen = 2 + 2 + 4 + 4 + 4 + 4 + 4;
    memcpy(rec + n, &clen, 4); n += 4;
    uint16_t v16 = 1; memcpy(rec + n, &v16, 2); n += 2;
    memcpy(rec + n, &v16, 2); n += 2;
    sl = 4; memcpy(rec + n, &sl, 4); n += 4;
    memcpy(rec + n, "t/r2", 4); n += 4;
    sl = 4; memcpy(rec + n, &sl, 4); n += 4;
    memcpy(rec + n, "json", 4); n += 4;
    sl = 0; memcpy(rec + n, &sl, 4); n += 4;  /* metadata 条数 */
    fwrite(rec, 1, n, fp);
    n = 0;
    rec[n++] = 5;
    uint32_t mlen = 22 + 2;
    memcpy(rec + n, &mlen, 4); n += 4;
    memcpy(rec + n, &v16, 2); n += 2;
    uint32_t seq = 1; memcpy(rec + n, &seq, 4); n += 4;
    uint64_t ts = 1000000000ULL;
    memcpy(rec + n, &ts, 8); n += 8;
    memcpy(rec + n, &ts, 8); n += 8;
    memcpy(rec + n, "{}", 2); n += 2;
    fwrite(rec, 1, n, fp);
    uint8_t footer[25] = {2, 20, 0, 0, 0};
    fwrite(footer, 1, 25, fp);
    fwrite("\x89MCAP0\r\n", 1, 8, fp);
    ASSERT(fclose(fp) == 0, "close r2 failed");
    reader = mcap_reader_open(corrupt);
    ASSERT(reader != NULL, "R2 private framing must stay readable");
    ASSERT(mcap_reader_next(reader, &msg) == 1 &&
           strcmp(msg.topic, "t/r2") == 0, "R2 message mismatch");
    ASSERT(mcap_reader_next(reader, &msg) == 0, "R2 clean EOF");
    ASSERT(mcap_reader_integrity(reader, &mlevel) == 0 &&
           mlevel == MCAP_INTEGRITY_NONE,
           "R2 integrity must be none, got %s",
           mcap_integrity_level_name(mlevel));
    mcap_reader_close(reader);
    PASS();
}


/* R4: 后续记录类型变更 + 重算 CRC 不得过 open/strict；duration 伪造同理 */
static void test_bag_type_and_duration_forgery_rejected(void) {
    TEST("later-record type change / duration forgery rejected");
    ensure_artifact_dir();
    const char* src = ARTIFACT_DIR "/integrity.bag";
    long size = file_size_of(src);
    ASSERT(size > 100, "source bag missing");
    const char* path = ARTIFACT_DIR "/check.bag";
    uint8_t* buf = (uint8_t*)malloc((size_t)size);
    ASSERT(buf != NULL, "malloc failed");

    /* 改 t/alpha 最后一条记录的 type_id，重算 records+header CRC：
     * flags 保持 0 的 crafted 文件必须 open 失败（writer 对同形态
     * 必打 INDEX_PARTIAL|INCOMPLETE） */
    ASSERT(copy_prefix(src, path, size) == 0, "copy failed");
    FILE* fp = fopen(path, "r+b");
    ASSERT(fp != NULL && fread(buf, 1, (size_t)size, fp) == (size_t)size,
           "read failed");
    uint64_t index_offset;
    memcpy(&index_offset, buf + 24, 8);
    uint64_t last_offset;
    memcpy(&last_offset, buf + index_offset + 8 + 80, 8);
    ASSERT(last_offset > 64 && last_offset < index_offset,
           "last_offset=%llu", (unsigned long long)last_offset);
    buf[last_offset] ^= 0xFF;
    uint32_t records_crc = test_crc32(buf + 64,
                                      (size_t)index_offset - 64);
    memcpy(buf + 36, &records_crc, 4);
    memset(buf + 40, 0, 4);
    uint32_t header_crc = test_crc32(buf, 64);
    memcpy(buf + 40, &header_crc, 4);
    ASSERT(fseek(fp, 0, SEEK_SET) == 0 &&
           fwrite(buf, 1, (size_t)size, fp) == (size_t)size &&
           fclose(fp) == 0, "rewrite failed");
    BagReader* reader = bag_reader_open(path);
    ASSERT(reader == NULL,
           "later-record type change must fail open despite valid CRCs");
    if (reader) bag_reader_close(reader);
    reader = bag_reader_open_strict(path);
    ASSERT(reader == NULL, "strict must reject type-change forgery");
    if (reader) bag_reader_close(reader);

    /* header duration 伪造 + 重算 header CRC：与首末时间戳对账挡住 */
    ASSERT(copy_prefix(src, path, size) == 0, "copy failed");
    fp = fopen(path, "r+b");
    ASSERT(fp != NULL && fread(buf, 1, (size_t)size, fp) == (size_t)size,
           "read failed");
    uint64_t fake_dur = 999999999ULL;
    memcpy(buf + 16, &fake_dur, 8);
    memset(buf + 40, 0, 4);
    header_crc = test_crc32(buf, 64);
    memcpy(buf + 40, &header_crc, 4);
    ASSERT(fseek(fp, 0, SEEK_SET) == 0 &&
           fwrite(buf, 1, (size_t)size, fp) == (size_t)size &&
           fclose(fp) == 0, "rewrite failed");
    free(buf);
    reader = bag_reader_open(path);
    ASSERT(reader == NULL, "duration forgery must fail open");
    if (reader) bag_reader_close(reader);
    PASS();
}

/* R4: flowctl bag check 默认退出码区分完整/降级，--allow-legacy 显式放行 */
static void test_flowctl_check_exit_codes(void) {
    TEST("flowctl bag check exit codes: complete 0, degraded 2");
    ensure_artifact_dir();
    const char* src = ARTIFACT_DIR "/integrity.bag";
    long size = file_size_of(src);
    ASSERT(size > 100, "source bag missing");
    const char* path = ARTIFACT_DIR "/check.bag";
    char output[2048];

    char* complete_argv[] = {
        FLOWCTL_TEST_BIN, "bag", "check", (char*)src, NULL
    };
    int rc = run_flowctl_capture(complete_argv, output, sizeof(output));
    ASSERT(rc == 0, "complete bag check rc=%d out=%s", rc, output);

    /* v5->v4 降级：默认 rc=2 不放行，--allow-legacy rc=0，--strict rc=1 */
    ASSERT(copy_prefix(src, path, size) == 0, "copy failed");
    ASSERT(set_byte_at(path, 4, 4) == 0, "downgrade failed");
    char* degraded_argv[] = {
        FLOWCTL_TEST_BIN, "bag", "check", (char*)path, NULL
    };
    rc = run_flowctl_capture(degraded_argv, output, sizeof(output));
    ASSERT(rc == 2, "degraded bag check rc=%d out=%s", rc, output);
    ASSERT(strstr(output, "DEGRADED") != NULL,
           "missing DEGRADED marker: %s", output);
    char* allow_argv[] = {
        FLOWCTL_TEST_BIN, "bag", "check", (char*)path,
        "--allow-legacy", NULL
    };
    rc = run_flowctl_capture(allow_argv, output, sizeof(output));
    ASSERT(rc == 0, "allow-legacy check rc=%d out=%s", rc, output);
    char* strict_argv[] = {
        FLOWCTL_TEST_BIN, "bag", "check", (char*)path, "--strict", NULL
    };
    rc = run_flowctl_capture(strict_argv, output, sizeof(output));
    ASSERT(rc == 1, "strict check rc=%d out=%s", rc, output);
    PASS();
}

static long find_mcap_record(const uint8_t* buf, long size, uint8_t want) {
    long pos = 8;
    while (pos + 9 <= size - 8) {
        uint64_t len;
        memcpy(&len, buf + pos + 1, 8);
        if (buf[pos] == want) return pos;
        pos += 9 + (long)len;
    }
    return -1;
}

static uint8_t* load_file_bytes(const char* path, long size) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return NULL;
    uint8_t* buf = (uint8_t*)malloc((size_t)size);
    if (!buf || fread(buf, 1, (size_t)size, fp) != (size_t)size) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    return buf;
}

static int store_file_bytes(const char* path, const uint8_t* buf, long size) {
    FILE* fp = fopen(path, "wb");
    if (!fp) return -1;
    int ok = fwrite(buf, 1, (size_t)size, fp) == (size_t)size;
    return fclose(fp) == 0 && ok ? 0 : -1;
}

/* R4: MCAP strict 预验（交付前拒绝）+ Statistics 对账 + 中途注册往返 */
static void test_mcap_strict_preverify(void) {
    TEST("mcap strict pre-verify, stats reconcile, mid-register");
    ensure_artifact_dir();
    const char* src = ARTIFACT_DIR "/std.mcap";
    long size = file_size_of(src);
    ASSERT(size > 100, "std mcap missing");
    const char* path = ARTIFACT_DIR "/strict.mcap";
    McapMessage msg;
    int rc, seen;

    /* 完好文件 strict 打开即 full-crc，播 3 条干净 EOF */
    McapReader* reader = mcap_reader_open_strict(src);
    ASSERT(reader != NULL, "strict must accept complete std mcap");
    McapIntegrityLevel mlevel = MCAP_INTEGRITY_NONE;
    ASSERT(mcap_reader_integrity(reader, &mlevel) == 0 &&
           mlevel == MCAP_INTEGRITY_FULL,
           "strict integrity at open=%s",
           mcap_integrity_level_name(mlevel));
    seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    ASSERT(rc == 0 && seen == 3, "seen=%d rc=%d", seen, rc);
    mcap_reader_close(reader);

    uint8_t* buf = load_file_bytes(src, size);
    ASSERT(buf != NULL, "load failed");
    long marker = -1;
    for (long i = 0; i + 13 < size; i++)
        if (memcmp(buf + i, "PAYLOADMARKER", 13) == 0) { marker = i; break; }
    long data_end_pos = find_mcap_record(buf, size, 15);
    long footer_pos = find_mcap_record(buf, size, 2);
    long stats_pos = find_mcap_record(buf, size, 11);
    ASSERT(marker > 0 && data_end_pos > 0 && footer_pos > 0 &&
           stats_pos > 0, "record scan failed");

    /* payload 翻字节：strict 交付前拒绝（open 返回 NULL） */
    buf[marker] ^= 0xFF;
    ASSERT(store_file_bytes(path, buf, size) == 0, "store failed");
    reader = mcap_reader_open_strict(path);
    ASSERT(reader == NULL, "strict must reject payload flip at open");
    if (reader) mcap_reader_close(reader);

    /* payload 翻字节 + 双 CRC 清零：strict 拒绝；普通模式照常交付
     * 但等级 none 显形（降级不冒充 full） */
    memset(buf + data_end_pos + 9, 0, 4);
    memset(buf + footer_pos + 9 + 16, 0, 4);
    ASSERT(store_file_bytes(path, buf, size) == 0, "store failed");
    reader = mcap_reader_open_strict(path);
    ASSERT(reader == NULL, "strict must reject CRC-zeroed downgrade");
    if (reader) mcap_reader_close(reader);
    reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "normal open of CRC-zeroed file");
    seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    ASSERT(rc == 0 && seen == 3, "seen=%d rc=%d", seen, rc);
    ASSERT(mcap_reader_integrity(reader, &mlevel) == 0 &&
           mlevel == MCAP_INTEGRITY_NONE,
           "CRC-zeroed integrity must be none, got %s",
           mcap_integrity_level_name(mlevel));
    mcap_reader_close(reader);
    free(buf);

    /* Statistics 说谎（message_count+1，重算 summary_crc）：
     * strict 预验对账拒绝；普通模式播完 Footer 处 -1 不冒充 EOF */
    buf = load_file_bytes(src, size);
    ASSERT(buf != NULL, "reload failed");
    uint64_t stats_count;
    memcpy(&stats_count, buf + stats_pos + 9, 8);
    stats_count++;
    memcpy(buf + stats_pos + 9, &stats_count, 8);
    uint64_t summary_start;
    memcpy(&summary_start, buf + footer_pos + 9, 8);
    ASSERT(summary_start > 0 && summary_start < (uint64_t)footer_pos,
           "summary_start=%llu", (unsigned long long)summary_start);
    uint32_t summary_crc = test_crc32(
        buf + summary_start,
        (size_t)(footer_pos + 9 + 16) - (size_t)summary_start);
    memcpy(buf + footer_pos + 9 + 16, &summary_crc, 4);
    ASSERT(store_file_bytes(path, buf, size) == 0, "store failed");
    free(buf);
    reader = mcap_reader_open_strict(path);
    ASSERT(reader == NULL, "strict must reject lying Statistics");
    if (reader) mcap_reader_close(reader);
    reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "normal open of stats-lying file");
    seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    ASSERT(seen == 3 && rc == -1,
           "stats lie must error at footer, seen=%d rc=%d", seen, rc);
    mcap_reader_close(reader);

    /* 中途注册 channel：writer 写消息后注册新 channel，自家 reader
     * （含 strict）必须读回两条不同 topic */
    const char* mid = ARTIFACT_DIR "/midreg.mcap";
    McapWriter* writer = mcap_writer_open(mid, "x-json");
    ASSERT(writer != NULL, "midreg writer open failed");
    uint16_t ch1 = mcap_writer_register_channel(writer, "t/first", "T", "{}");
    ASSERT(ch1 >= 1, "ch1 failed");
    ASSERT(mcap_writer_write_msg(writer, ch1, 1000000000ULL,
                                 "{}", 2) == 0, "write1 failed");
    uint16_t ch2 = mcap_writer_register_channel(writer, "t/second", "T", "{}");
    ASSERT(ch2 >= 1 && ch2 != ch1, "mid-register ch2=%u", ch2);
    ASSERT(mcap_writer_write_msg(writer, ch2, 1001000000ULL,
                                 "{}", 2) == 0, "write2 failed");
    ASSERT(mcap_writer_close(&writer) == 0, "midreg close failed");
    reader = mcap_reader_open_strict(mid);
    ASSERT(reader != NULL, "strict must read mid-register file");
    ASSERT(mcap_reader_next(reader, &msg) == 1 &&
           strcmp(msg.topic, "t/first") == 0, "first topic=%s", msg.topic);
    ASSERT(mcap_reader_next(reader, &msg) == 1 &&
           strcmp(msg.topic, "t/second") == 0, "second topic=%s", msg.topic);
    ASSERT(mcap_reader_next(reader, &msg) == 0, "midreg clean EOF");
    ASSERT(mcap_reader_channel_count(reader) == 2,
           "channels=%d", mcap_reader_channel_count(reader));
    mcap_reader_close(reader);
    PASS();
}

/* R5: strict 快照绑定 + Statistics 唯一/分区 + 回放默认 strict */
static void test_r5_strict_snapshot_and_defaults(void) {
    TEST("r5 strict snapshot, stats partition, replay defaults");
    ensure_artifact_dir();
    char output[2048];
    int rc, seen;
    McapMessage msg;

    /* MCAP strict 打开后源文件被截断：交付仍是预验通过的快照 */
    const char* msrc = ARTIFACT_DIR "/std.mcap";
    long msize = file_size_of(msrc);
    ASSERT(msize > 100, "std mcap missing");
    const char* mpath = ARTIFACT_DIR "/snap.mcap";
    ASSERT(copy_prefix(msrc, mpath, msize) == 0, "copy failed");
    McapReader* mreader = mcap_reader_open_strict(mpath);
    ASSERT(mreader != NULL && mreader->snapshot == 1,
           "strict mcap must snapshot");
    ASSERT(copy_prefix(msrc, mpath, 100) == 0, "truncate source");
    seen = 0;
    while ((rc = mcap_reader_next(mreader, &msg)) == 1) {
        ASSERT(strstr((const char*)msg.data, "PAYLOADMARKER") != NULL,
               "snapshot payload corrupted: %s", msg.data);
        seen++;
    }
    ASSERT(rc == 0 && seen == 3,
           "snapshot delivery seen=%d rc=%d", seen, rc);
    mcap_reader_close(mreader);

    /* bag strict 同口径：打开后截断源文件，回放快照 3 条 */
    const char* bsrc = ARTIFACT_DIR "/integrity.bag";
    long bsize = file_size_of(bsrc);
    ASSERT(bsize > 100, "integrity bag missing");
    const char* bpath = ARTIFACT_DIR "/snap.bag";
    ASSERT(copy_prefix(bsrc, bpath, bsize) == 0, "copy failed");
    BagReader* breader = bag_reader_open_strict(bpath);
    ASSERT(breader != NULL, "strict bag open failed");
    ASSERT(copy_prefix(bsrc, bpath, 100) == 0, "truncate source");
    BagReplayOptions options;
    memset(&options, 0, sizeof(options));
    options.publish_fn = noop_publish_cb;
    uint64_t played = 0;
    ASSERT(bag_reader_play_with_options(breader, &options, &played) ==
               ERR_OK && played == 3,
           "snapshot play played=%llu",
           (unsigned long long)played);
    bag_reader_close(breader);

    /* 重复 Statistics（第二条说谎 999，重算 summary_crc）：
     * strict 预验拒绝；流式交付后 Footer 前显式 -1 不换账 */
    uint8_t* buf = load_file_bytes(msrc, msize);
    ASSERT(buf != NULL, "load failed");
    long stats_pos = find_mcap_record(buf, msize, 11);
    long footer_pos = find_mcap_record(buf, msize, 2);
    long data_end_pos = find_mcap_record(buf, msize, 15);
    ASSERT(stats_pos > 0 && footer_pos > stats_pos &&
           data_end_pos > 0 && data_end_pos < stats_pos,
           "record scan failed");
    uint64_t stats_len;
    memcpy(&stats_len, buf + stats_pos + 1, 8);
    long stats_rec = 9 + (long)stats_len;
    long new_size = msize + stats_rec;
    uint8_t* dup = (uint8_t*)malloc((size_t)new_size);
    ASSERT(dup != NULL, "alloc failed");
    memcpy(dup, buf, (size_t)footer_pos);
    memcpy(dup + footer_pos, buf + stats_pos, (size_t)stats_rec);
    uint64_t lie = 999;
    memcpy(dup + footer_pos + 9, &lie, 8);
    memcpy(dup + footer_pos + stats_rec, buf + footer_pos,
           (size_t)(msize - footer_pos));
    long new_footer = footer_pos + stats_rec;
    uint64_t summary_start;
    memcpy(&summary_start, dup + new_footer + 9, 8);
    uint32_t summary_crc = test_crc32(
        dup + summary_start,
        (size_t)(new_footer + 9 + 16) - (size_t)summary_start);
    memcpy(dup + new_footer + 9 + 16, &summary_crc, 4);
    const char* dpath = ARTIFACT_DIR "/dupstats.mcap";
    ASSERT(store_file_bytes(dpath, dup, new_size) == 0, "store failed");
    free(dup);
    mreader = mcap_reader_open_strict(dpath);
    ASSERT(mreader == NULL, "strict must reject duplicate Statistics");
    if (mreader) mcap_reader_close(mreader);
    mreader = mcap_reader_open(dpath);
    ASSERT(mreader != NULL, "streaming open dup stats");
    seen = 0;
    while ((rc = mcap_reader_next(mreader, &msg)) == 1) seen++;
    ASSERT(seen == 3 && rc == -1,
           "dup stats streaming seen=%d rc=%d", seen, rc);
    mcap_reader_close(mreader);

    /* Statistics 藏进 data 区（DataEnd 前插入同内容，重算双 CRC
     * 与 summary 偏移）：strict 分区校验拒绝 */
    uint8_t* ins = (uint8_t*)malloc((size_t)new_size);
    ASSERT(ins != NULL, "alloc failed");
    memcpy(ins, buf, (size_t)data_end_pos);
    memcpy(ins + data_end_pos, buf + stats_pos, (size_t)stats_rec);
    memcpy(ins + data_end_pos + stats_rec, buf + data_end_pos,
           (size_t)(msize - data_end_pos));
    long new_data_end = data_end_pos + stats_rec;
    new_footer = footer_pos + stats_rec;
    uint32_t data_crc = test_crc32(ins, (size_t)new_data_end);
    memcpy(ins + new_data_end + 9, &data_crc, 4);
    memcpy(&summary_start, ins + new_footer + 9, 8);
    summary_start += (uint64_t)stats_rec;
    memcpy(ins + new_footer + 9, &summary_start, 8);
    uint64_t summary_offset_start;
    memcpy(&summary_offset_start, ins + new_footer + 9 + 8, 8);
    if (summary_offset_start != 0) {
        summary_offset_start += (uint64_t)stats_rec;
        memcpy(ins + new_footer + 9 + 8, &summary_offset_start, 8);
    }
    summary_crc = test_crc32(
        ins + summary_start,
        (size_t)(new_footer + 9 + 16) - (size_t)summary_start);
    memcpy(ins + new_footer + 9 + 16, &summary_crc, 4);
    ASSERT(store_file_bytes(dpath, ins, new_size) == 0, "store failed");
    free(ins);
    free(buf);
    mreader = mcap_reader_open_strict(dpath);
    ASSERT(mreader == NULL,
           "strict must reject Statistics in data section");
    if (mreader) mcap_reader_close(mreader);

    /* flowctl 默认口径：info 降级 rc=2；play 默认 strict 拒绝
     * 降级并提示 --allow-legacy（播前门，不启 pipeline） */
    const char* degraded = ARTIFACT_DIR "/r5degraded.bag";
    ASSERT(copy_prefix(bsrc, degraded, bsize) == 0, "copy failed");
    ASSERT(set_byte_at(degraded, 4, 4) == 0, "downgrade failed");
    char* info_ok_argv[] = {
        FLOWCTL_TEST_BIN, "bag", "info", (char*)bsrc, NULL
    };
    rc = run_flowctl_capture(info_ok_argv, output, sizeof(output));
    ASSERT(rc == 0, "info complete rc=%d out=%s", rc, output);
    char* info_deg_argv[] = {
        FLOWCTL_TEST_BIN, "bag", "info", (char*)degraded, NULL
    };
    rc = run_flowctl_capture(info_deg_argv, output, sizeof(output));
    ASSERT(rc == 2, "info degraded rc=%d out=%s", rc, output);
    char* play_deg_argv[] = {
        FLOWCTL_TEST_BIN, "bag", "play", (char*)degraded, NULL
    };
    rc = run_flowctl_capture(play_deg_argv, output, sizeof(output));
    ASSERT(rc == 1 && strstr(output, "--allow-legacy") != NULL,
           "play default strict rc=%d out=%s", rc, output);
    PASS();
}

/* R6: 流式分区与 strict 同口径 + 64 位定位 + 共用快照 */
static uint8_t* insert_bytes(const uint8_t* buf, long size, long pos,
                             const uint8_t* rec, long rec_len,
                             long* new_size) {
    *new_size = size + rec_len;
    uint8_t* out = (uint8_t*)malloc((size_t)*new_size);
    if (!out) return NULL;
    memcpy(out, buf, (size_t)pos);
    memcpy(out + pos, rec, (size_t)rec_len);
    memcpy(out + pos + rec_len, buf + pos, (size_t)(size - pos));
    return out;
}

static int streaming_rc(const char* path, int* seen_out) {
    McapReader* reader = mcap_reader_open(path);
    if (!reader) { *seen_out = 0; return -2; }
    McapMessage msg;
    int rc, seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    *seen_out = seen;
    mcap_reader_close(reader);
    return rc;
}

static void test_r6_streaming_partition_and_snapshot64(void) {
    TEST("r6 streaming partition, snapshot64");
    ensure_artifact_dir();
    const char* src = ARTIFACT_DIR "/std.mcap";
    const char* path = ARTIFACT_DIR "/r6.mcap";
    long size = file_size_of(src);
    ASSERT(size > 100, "std mcap missing");
    uint8_t* buf = load_file_bytes(src, size);
    ASSERT(buf != NULL, "load failed");
    long data_end_pos = find_mcap_record(buf, size, 15);
    long footer_pos = find_mcap_record(buf, size, 2);
    long stats_pos = find_mcap_record(buf, size, 11);
    long schema_pos = find_mcap_record(buf, size, 3);
    ASSERT(data_end_pos > 0 && footer_pos > data_end_pos &&
           stats_pos > data_end_pos && schema_pos > 0,
           "record scan failed");
    int seen = 0, rc;
    long new_size;
    uint8_t* crafted;

    /* 第二条 Header（data 区插入首条 Header 副本）：流式 -1 */
    uint64_t hdr_len;
    memcpy(&hdr_len, buf + 8 + 1, 8);
    crafted = insert_bytes(buf, size, data_end_pos, buf + 8,
                           9 + (long)hdr_len, &new_size);
    ASSERT(crafted != NULL, "alloc failed");
    ASSERT(store_file_bytes(path, crafted, new_size) == 0, "store");
    free(crafted);
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1, "second Header streaming rc=%d seen=%d", rc, seen);

    /* Statistics 藏 data 区：流式 -1（R5 只验 strict） */
    uint64_t stats_len;
    memcpy(&stats_len, buf + stats_pos + 1, 8);
    long stats_rec = 9 + (long)stats_len;
    crafted = insert_bytes(buf, size, data_end_pos, buf + stats_pos,
                           stats_rec, &new_size);
    ASSERT(crafted != NULL, "alloc failed");
    ASSERT(store_file_bytes(path, crafted, new_size) == 0, "store");
    free(crafted);
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1 && seen == 3,
           "data-section Statistics streaming rc=%d seen=%d", rc, seen);

    /* 重复相同 Statistics（重算 summary_crc）：流式第二条 -1，
     * strict 预验同样拒绝 */
    crafted = insert_bytes(buf, size, footer_pos, buf + stats_pos,
                           stats_rec, &new_size);
    ASSERT(crafted != NULL, "alloc failed");
    long new_footer = footer_pos + stats_rec;
    uint64_t summary_start;
    memcpy(&summary_start, crafted + new_footer + 9, 8);
    uint32_t summary_crc = test_crc32(
        crafted + summary_start,
        (size_t)(new_footer + 9 + 16) - (size_t)summary_start);
    memcpy(crafted + new_footer + 9 + 16, &summary_crc, 4);
    ASSERT(store_file_bytes(path, crafted, new_size) == 0, "store");
    free(crafted);
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1 && seen == 3,
           "duplicate identical Statistics streaming rc=%d seen=%d",
           rc, seen);
    McapReader* strict = mcap_reader_open_strict(path);
    ASSERT(strict == NULL, "strict must reject duplicate Statistics");
    if (strict) mcap_reader_close(strict);

    /* summary 索引记录（SummaryOffset）出现在 DataEnd 前：流式 -1 */
    uint8_t summary_offset_rec[9] = {14, 0, 0, 0, 0, 0, 0, 0, 0};
    crafted = insert_bytes(buf, size, data_end_pos, summary_offset_rec,
                           9, &new_size);
    ASSERT(crafted != NULL, "alloc failed");
    ASSERT(store_file_bytes(path, crafted, new_size) == 0, "store");
    free(crafted);
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1, "summary index before DataEnd rc=%d", rc);

    /* DataEnd 后新 schema（id 改 99，重算 summary_crc）：流式 -1 */
    uint64_t schema_len;
    memcpy(&schema_len, buf + schema_pos + 1, 8);
    long schema_rec = 9 + (long)schema_len;
    crafted = insert_bytes(buf, size, footer_pos, buf + schema_pos,
                           schema_rec, &new_size);
    ASSERT(crafted != NULL, "alloc failed");
    uint16_t new_id = 99;
    memcpy(crafted + footer_pos + 9, &new_id, 2);
    new_footer = footer_pos + schema_rec;
    memcpy(&summary_start, crafted + new_footer + 9, 8);
    summary_crc = test_crc32(
        crafted + summary_start,
        (size_t)(new_footer + 9 + 16) - (size_t)summary_start);
    memcpy(crafted + new_footer + 9 + 16, &summary_crc, 4);
    ASSERT(store_file_bytes(path, crafted, new_size) == 0, "store");
    free(crafted);
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1 && seen == 3,
           "new schema after DataEnd rc=%d seen=%d", rc, seen);

    /* 第二条 DataEnd：流式 -1 */
    crafted = insert_bytes(buf, size, data_end_pos + 13,
                           buf + data_end_pos, 13, &new_size);
    ASSERT(crafted != NULL, "alloc failed");
    ASSERT(store_file_bytes(path, crafted, new_size) == 0, "store");
    free(crafted);
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1, "second DataEnd streaming rc=%d", rc);

    /* 缺 DataEnd 的 Footer（删 DataEnd 记录）：流式 -1 不冒充 EOF */
    new_size = size - 13;
    crafted = (uint8_t*)malloc((size_t)new_size);
    ASSERT(crafted != NULL, "alloc failed");
    memcpy(crafted, buf, (size_t)data_end_pos);
    memcpy(crafted + data_end_pos, buf + data_end_pos + 13,
           (size_t)(size - data_end_pos - 13));
    ASSERT(store_file_bytes(path, crafted, new_size) == 0, "store");
    free(crafted);
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1 && seen == 3,
           "footer without DataEnd rc=%d seen=%d", rc, seen);
    free(buf);

    /* 共用快照：源不存在显式 NULL；完好源快照可读且定位在头 */
    ASSERT(record_snapshot_file(ARTIFACT_DIR "/no-such.mcap") == NULL,
           "snapshot of missing file must fail");
    FILE* snap = record_snapshot_file(src);
    ASSERT(snap != NULL, "snapshot failed");
    uint8_t magic[8];
    ASSERT(fread(magic, 1, 8, snap) == 8 &&
           memcmp(magic, "\x89MCAP0\r\n", 8) == 0, "snapshot magic");
    ASSERT(record_fseek64(snap, 0, SEEK_END) == 0 &&
           record_ftell64(snap) == size, "snapshot size64");
    fclose(snap);

#if !defined(_WIN32)
    /* 64 位定位：3GB sparse 文件 seek/tell 不截断（不真写 3GB） */
    FILE* sparse = tmpfile();
    ASSERT(sparse != NULL, "tmpfile failed");
    const int64_t three_gb = (int64_t)3 * 1024 * 1024 * 1024;
    ASSERT(ftruncate(fileno(sparse), (off_t)three_gb) == 0,
           "ftruncate sparse failed");
    ASSERT(record_fseek64(sparse, 0, SEEK_END) == 0 &&
           record_ftell64(sparse) == three_gb,
           "ftell64=%lld", (long long)record_ftell64(sparse));
    const int64_t pos25 = (int64_t)5 * 512 * 1024 * 1024;
    ASSERT(record_fseek64(sparse, pos25, SEEK_SET) == 0 &&
           fputc(0x5A, sparse) != EOF &&
           record_fseek64(sparse, pos25, SEEK_SET) == 0 &&
           fgetc(sparse) == 0x5A, "seek64 beyond 2GB readback");
    fclose(sparse);
#endif
    PASS();
}


/* R7: MCAP chunk 能力边界——无压缩 chunk 真交付、压缩点名拒绝、
 * chunk CRC/时间窗/嵌套/未知内层 op/Statistics chunk_count 对账 */
typedef struct { uint8_t buf[16384]; size_t len; } R7Buf;

static void r7_put(R7Buf* b, const void* data, size_t n) {
    memcpy(b->buf + b->len, data, n);
    b->len += n;
}
static void r7_u16(R7Buf* b, uint16_t v) { r7_put(b, &v, 2); }
static void r7_u32(R7Buf* b, uint32_t v) { r7_put(b, &v, 4); }
static void r7_u64(R7Buf* b, uint64_t v) { r7_put(b, &v, 8); }
static void r7_str(R7Buf* b, const char* s) {
    r7_u32(b, (uint32_t)strlen(s));
    r7_put(b, s, strlen(s));
}
static void r7_record(R7Buf* b, uint8_t op, const R7Buf* payload) {
    r7_put(b, &op, 1);
    r7_u64(b, payload->len);
    r7_put(b, payload->buf, payload->len);
}

/* 造官方形态 chunk 文件：Header + Chunk{schema,channel,msg x2} +
 * MessageIndex + DataEnd + summary{schema,channel,chunkindex,
 * statistics} + summary_offset + Footer，双 CRC 真算。
 * compression="zstd" 且构建有 libzstd 时内层真压缩（无则假字节
 * 走点名拒绝）；inner_mode: 0 正常 / 1 嵌套 chunk / 2 未知内层
 * op / 3 时间窗说谎 / 4 内层 MessageIndex 垃圾 / 5 内层尾随
 * 垃圾 / 6 时间窗 0/0 / 7 uncompressed_crc=0。
 * index_mode: 0 正常 / 1 MessageIndex 条目垃圾 / 2 ChunkIndex
 * offset 说谎 / 3 ChunkIndex 尺寸说谎 / 4 SummaryOffset 说谎
 * / 5 SummaryOffset 组长过短(5) / 6 组长过长吞下一组
 * / 7 MetadataIndex 假目标(Header) / 8 AttachmentIndex 假目标
 * / 9 MetadataIndex 真目标 / 10 MetadataIndex name 说谎
 * / 11 SummaryOffset 重复 group_opcode（二次方扫描形态）
 * / 12 SummaryOffset 空组 start 指向 data 区
 * / 13 footer summary_start 谎报进 data 区（组本身真实）
 * / 14 footer summary_offset_start 谎报到 summary 区起点
 * / 15 空组 start 恰等于 summary_offset_start（指向 SO 区）
 * / 16 footer summary_start 跳过首批 summary 记录
 * （双 CRC 均按 crafted 内容重算，索引对账须独立挡住）。 */
static int r7_build_chunk_file(const char* path, const char* compression,
                               uint32_t crc_xor, uint32_t stats_chunks,
                               int inner_mode, uint64_t uncomp_delta,
                               int index_mode) {
    R7Buf schema = {{0}, 0}, channel = {{0}, 0}, inner = {{0}, 0};
    r7_u16(&schema, 1); r7_str(&schema, "T");
    r7_str(&schema, "jsonschema");
    r7_u32(&schema, 2); r7_put(&schema, "{}", 2);
    r7_u16(&channel, 1); r7_u16(&channel, 1);
    r7_str(&channel, "t/chunk"); r7_str(&channel, "json");
    r7_u32(&channel, 0);  /* metadata map 空 */
    if (compression[0] && inner_mode != 0) {
        r7_put(&inner, "ZSTDFAKEBYTES", 13);
    } else if (inner_mode == 1) {
        R7Buf nested = {{0}, 0};
        uint8_t zeros[40] = {0};
        r7_put(&nested, zeros, sizeof(zeros));
        r7_record(&inner, 6, &nested);
    } else if (inner_mode == 2) {
        R7Buf unk = {{0}, 0};
        r7_u32(&unk, 0xDEADBEEFu);
        r7_record(&inner, 99, &unk);
    } else {
        r7_record(&inner, 3, &schema);
        r7_record(&inner, 4, &channel);
        for (int i = 0; i < 2; i++) {
            R7Buf msg = {{0}, 0};
            r7_u16(&msg, 1);
            r7_u32(&msg, (uint32_t)i);
            r7_u64(&msg, 1000000000ULL + (uint64_t)i * 1000000ULL);
            r7_u64(&msg, 1000000000ULL + (uint64_t)i * 1000000ULL);
            char payload[16];
            snprintf(payload, sizeof(payload), "CHUNKMSG%d", i);
            r7_put(&msg, payload, strlen(payload));
            r7_record(&inner, 5, &msg);
        }
    }
    if (inner_mode == 4) {
        R7Buf mi = {{0}, 0};
        uint8_t ff[13];
        memset(ff, 0xFF, sizeof(ff));
        r7_put(&mi, ff, sizeof(ff));
        r7_record(&inner, 7, &mi);  /* MessageIndex 不许在 chunk 内 */
    } else if (inner_mode == 5) {
        r7_put(&inner, "GARBAGE!", 8);  /* 内层尾随垃圾 */
    }
    /* records 面：zstd 真压缩（构建有 libzstd 时），否则原样 */
    R7Buf records = {{0}, 0};
#if defined(FLOWENGINE_USE_ZSTD)
    if (strcmp(compression, "zstd") == 0 && inner_mode == 0) {
        size_t bound = ZSTD_compressBound(inner.len);
        records.len = ZSTD_compress(records.buf, bound,
                                    inner.buf, inner.len, 3);
        if (ZSTD_isError(records.len)) return -1;
    } else
#endif
    {
        r7_put(&records, inner.buf, inner.len);
    }
    R7Buf chunk = {{0}, 0};
    r7_u64(&chunk, inner_mode == 3 ? 2000000000ULL
                   : inner_mode == 6 ? 0 : 1000000000ULL);
    r7_u64(&chunk, inner_mode == 3 ? 3000000000ULL
                   : inner_mode == 6 ? 0 : 1001000000ULL);
    r7_u64(&chunk, inner.len + uncomp_delta);
    r7_u32(&chunk, inner_mode == 7 ? 0
                   : test_crc32(inner.buf, inner.len) ^ crc_xor);
    r7_str(&chunk, compression);
    r7_u64(&chunk, records.len);
    r7_put(&chunk, records.buf, records.len);

    R7Buf f = {{0}, 0};
    r7_put(&f, "\x89MCAP0\r\n", 8);
    R7Buf header = {{0}, 0};
    r7_str(&header, "x-json"); r7_str(&header, "r7-test");
    r7_record(&f, 1, &header);
    size_t chunk_offset = f.len;
    r7_record(&f, 6, &chunk);
    size_t midx_offset = f.len;
    /* MessageIndex 条目偏移 = 消息记录在未压缩 records 内的真实
     * 偏移（schema/channel 记录之后），R9 索引对账逐条验。
     * index_mode=1: 条目全 0xFF 垃圾（说谎索引）。 */
    size_t msg0_off = (9 + schema.len) + (9 + channel.len);
    size_t msg1_off = msg0_off + 9 + 22 + strlen("CHUNKMSG0");
    R7Buf midx = {{0}, 0};
    r7_u16(&midx, 1); r7_u32(&midx, 32);
    if (index_mode == 1) {
        uint8_t ff[32];
        memset(ff, 0xFF, sizeof(ff));
        r7_put(&midx, ff, sizeof(ff));
    } else {
        r7_u64(&midx, 1000000000ULL); r7_u64(&midx, msg0_off);
        r7_u64(&midx, 1001000000ULL); r7_u64(&midx, msg1_off);
    }
    r7_record(&f, 7, &midx);
    size_t metadata_offset = f.len;
    size_t metadata_len = 0;
    if (index_mode == 9 || index_mode == 10) {
        R7Buf meta = {{0}, 0};
        r7_str(&meta, "run-info");
        r7_u32(&meta, 0);  /* metadata map 空 */
        metadata_len = 9 + meta.len;
        r7_record(&f, 12, &meta);
    }
    uint32_t data_crc = test_crc32(f.buf, f.len);
    R7Buf data_end = {{0}, 0};
    r7_u32(&data_end, data_crc);
    r7_record(&f, 15, &data_end);
    size_t summary_start = f.len;
    r7_record(&f, 3, &schema);
    r7_record(&f, 4, &channel);
    /* ChunkIndex 规范布局：start/end/offset/length +
     * message_index_offsets map + message_index_length +
     * compression + compressed/uncompressed_size。
     * index_mode=2: chunk_start_offset 说谎；3: uncompressed
     * 尺寸说谎。 */
    R7Buf cidx = {{0}, 0};
    r7_u64(&cidx, inner_mode == 6 ? 0 : 1000000000ULL);
    r7_u64(&cidx, inner_mode == 6 ? 0 : 1001000000ULL);
    r7_u64(&cidx, index_mode == 2 ? 999999ULL : chunk_offset);
    r7_u64(&cidx, chunk.len + 9);
    r7_u32(&cidx, 10);
    r7_u16(&cidx, 1); r7_u64(&cidx, midx_offset);
    r7_u64(&cidx, 9 + midx.len);
    r7_str(&cidx, compression);
    r7_u64(&cidx, records.len);
    r7_u64(&cidx, inner.len + uncomp_delta +
                  (index_mode == 3 ? 12345ULL : 0));
    r7_record(&f, 8, &cidx);
    if (index_mode >= 7 && index_mode <= 10) {
        R7Buf sidx = {{0}, 0};
        if (index_mode == 9 || index_mode == 10) {
            r7_u64(&sidx, metadata_offset);
            r7_u64(&sidx, metadata_len);
            r7_str(&sidx, index_mode == 10 ? "other-name" : "run-info");
            r7_record(&f, 13, &sidx);
        } else {
            /* 假目标：指向 Header 记录（offset 8），长度/name 自洽
             * 也不许过——目标 opcode 不是 Metadata/Attachment */
            r7_u64(&sidx, 8);
            r7_u64(&sidx, 9 + 4 + 6 + 4 + 7);
            r7_str(&sidx, "run-info");
            r7_record(&f, index_mode == 7 ? 13 : 10, &sidx);
        }
    }
    size_t stats_offset = f.len;
    R7Buf stats = {{0}, 0};
    r7_u64(&stats, 2);            /* message_count */
    r7_u16(&stats, 1);            /* schema_count */
    r7_u32(&stats, 1);            /* channel_count */
    r7_u32(&stats, 0);            /* attachment_count */
    r7_u32(&stats, (index_mode == 9 || index_mode == 10) ? 1 : 0);
    r7_u32(&stats, stats_chunks); /* chunk_count */
    r7_u64(&stats, 1000000000ULL);
    r7_u64(&stats, 1001000000ULL);
    r7_u32(&stats, 10);
    r7_u16(&stats, 1); r7_u64(&stats, 2);
    r7_record(&f, 11, &stats);
    size_t summary_offset_start = f.len;
    R7Buf soff = {{0}, 0};
    /* SummaryOffset 指向 Statistics 组真实区间（首字节 op=11）；
     * index_mode=4: group_op 说谎。 */
    uint8_t group_op = index_mode == 4 ? 8 : 11;
    r7_put(&soff, &group_op, 1);
    r7_u64(&soff, index_mode == 12 ? 8
                  : index_mode == 14 ? summary_start
                  : index_mode == 15 ? summary_offset_start
                                     : stats_offset);
    uint64_t group_len = summary_offset_start - stats_offset;
    if (index_mode == 5) group_len = 5;        /* 截断宣称 */
    if (index_mode == 6) group_len += 9 + 17;  /* 吞进 SummaryOffset 记录 */
    if (index_mode == 12 || index_mode == 14 || index_mode == 15)
        group_len = 0;                         /* 空组形态 */
    r7_u64(&soff, group_len);
    r7_record(&f, 14, &soff);
    if (index_mode == 11) r7_record(&f, 14, &soff);  /* 重复 SO */
    size_t footer_pos = f.len;
    /* R12: footer 声明区间说谎形态（summary_crc 按谎报范围
     * 重算真，边界对账须独立挡住） */
    size_t decl_summary_start = summary_start;
    size_t decl_summary_offset_start = summary_offset_start;
    if (index_mode == 13) decl_summary_start = chunk_offset;
    if (index_mode == 14) decl_summary_offset_start = summary_start;
    if (index_mode == 16) decl_summary_start = stats_offset;
    R7Buf footer = {{0}, 0};
    r7_u64(&footer, decl_summary_start);
    r7_u64(&footer, decl_summary_offset_start);
    r7_u32(&footer, 0);  /* summary_crc 占位，下面回填 */
    r7_record(&f, 2, &footer);
    uint32_t summary_crc = test_crc32(
        f.buf + decl_summary_start,
        footer_pos + 9 + 16 - decl_summary_start);
    memcpy(f.buf + footer_pos + 9 + 16, &summary_crc, 4);
    r7_put(&f, "\x89MCAP0\r\n", 8);
    return store_file_bytes(path, f.buf, (long)f.len);
}

static void test_r7_mcap_chunk_boundary(void) {
    TEST("r7/r8 mcap chunk: deliver/zstd/latch/inner checks");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/r7chunk.mcap";
    McapMessage msg;
    int rc, seen;

    /* 无压缩 chunk：流式+strict 均交付 2 条，seek_start 重播一致 */
    ASSERT(r7_build_chunk_file(path, "", 0, 1, 0, 0, 0) == 0, "build");
    McapReader* reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "chunk file must open");
    seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) {
        ASSERT(strcmp(msg.topic, "t/chunk") == 0, "topic=%s", msg.topic);
        char want[16];
        snprintf(want, sizeof(want), "CHUNKMSG%d", seen);
        ASSERT(strcmp((const char*)msg.data, want) == 0,
               "payload=%s want=%s", msg.data, want);
        seen++;
    }
    ASSERT(rc == 0 && seen == 2, "streaming seen=%d rc=%d err=%s",
           seen, rc, mcap_reader_last_error(reader));
    ASSERT(mcap_reader_seek_start(reader) == 0, "seek_start");
    seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    ASSERT(rc == 0 && seen == 2, "replay seen=%d rc=%d", seen, rc);
    mcap_reader_close(reader);
    reader = mcap_reader_open_strict(path);
    ASSERT(reader != NULL, "strict must accept uncompressed chunk");
    seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    ASSERT(rc == 0 && seen == 2, "strict seen=%d rc=%d", seen, rc);
    McapIntegrityLevel mlevel = MCAP_INTEGRITY_NONE;
    ASSERT(mcap_reader_integrity(reader, &mlevel) == 0 &&
           mlevel == MCAP_INTEGRITY_FULL, "chunk integrity full");
    mcap_reader_close(reader);

    /* zstd chunk：构建有 libzstd 时真解压交付（流式+strict），
     * 无则流式 -1 点名 zstd、strict 交付前拒绝 */
    ASSERT(r7_build_chunk_file(path, "zstd", 0, 1, 0, 0, 0) == 0, "build zstd");
#if defined(FLOWENGINE_USE_ZSTD)
    reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "zstd chunk file opens");
    seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) {
        char want[16];
        snprintf(want, sizeof(want), "CHUNKMSG%d", seen);
        ASSERT(strcmp((const char*)msg.data, want) == 0,
               "zstd payload=%s want=%s", msg.data, want);
        seen++;
    }
    ASSERT(rc == 0 && seen == 2, "zstd streaming seen=%d rc=%d err=%s",
           seen, rc, mcap_reader_last_error(reader));
    mcap_reader_close(reader);
    reader = mcap_reader_open_strict(path);
    ASSERT(reader != NULL, "strict must accept zstd chunk");
    seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    ASSERT(rc == 0 && seen == 2, "zstd strict seen=%d rc=%d", seen, rc);
    mcap_reader_close(reader);
    /* zstd 解压尺寸说谎（uncompressed_size+1）：拒绝零交付 */
    ASSERT(r7_build_chunk_file(path, "zstd", 0, 1, 0, 1, 0) == 0, "build zstd size");
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1 && seen == 0, "zstd size lie seen=%d rc=%d", seen, rc);
#else
    reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "zstd chunk file opens");
    rc = mcap_reader_next(reader, &msg);
    ASSERT(rc == -1 && strstr(mcap_reader_last_error(reader), "zstd"),
           "zstd must named-reject rc=%d err=%s", rc,
           mcap_reader_last_error(reader));
    mcap_reader_close(reader);
    reader = mcap_reader_open_strict(path);
    ASSERT(reader == NULL, "strict must reject zstd chunk at open");
    if (reader) mcap_reader_close(reader);
#endif
    /* lz4 chunk：解压未实现，点名拒绝（不冒充播完） */
    ASSERT(r7_build_chunk_file(path, "lz4", 0, 1, 0, 0, 0) == 0, "build lz4");
    reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "lz4 chunk file opens");
    rc = mcap_reader_next(reader, &msg);
    ASSERT(rc == -1 && strstr(mcap_reader_last_error(reader), "lz4"),
           "lz4 must named-reject rc=%d err=%s", rc,
           mcap_reader_last_error(reader));
    /* 错误锁存：重试恒 -1 保留首因，不跳过 chunk 走干净 EOF；
     * seek_start 清锁存后重播仍在同处 -1 */
    rc = mcap_reader_next(reader, &msg);
    ASSERT(rc == -1 && strstr(mcap_reader_last_error(reader), "lz4"),
           "latched retry rc=%d err=%s", rc,
           mcap_reader_last_error(reader));
    ASSERT(mcap_reader_seek_start(reader) == 0, "seek clears latch");
    rc = mcap_reader_next(reader, &msg);
    ASSERT(rc == -1 && strstr(mcap_reader_last_error(reader), "lz4"),
           "after seek rc=%d err=%s", rc, mcap_reader_last_error(reader));
    mcap_reader_close(reader);

    /* chunk CRC 翻转（外层双 CRC 仍真）：交付前拒绝，零交付 */
    ASSERT(r7_build_chunk_file(path, "", 1, 1, 0, 0, 0) == 0, "build crc");
    reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "crc chunk opens");
    rc = mcap_reader_next(reader, &msg);
    ASSERT(rc == -1 &&
           strstr(mcap_reader_last_error(reader), "uncompressed_crc"),
           "chunk crc rc=%d err=%s", rc, mcap_reader_last_error(reader));
    mcap_reader_close(reader);
    reader = mcap_reader_open_strict(path);
    ASSERT(reader == NULL, "strict must reject chunk crc flip");
    if (reader) mcap_reader_close(reader);

    /* Statistics chunk_count 说谎：流式播完 Footer -1，strict 拒绝 */
    ASSERT(r7_build_chunk_file(path, "", 0, 2, 0, 0, 0) == 0, "build stats");
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1 && seen == 2,
           "chunk_count lie streaming seen=%d rc=%d", seen, rc);
    reader = mcap_reader_open_strict(path);
    ASSERT(reader == NULL, "strict must reject chunk_count lie");
    if (reader) mcap_reader_close(reader);

    /* 嵌套 chunk / 未知内层 op / 时间窗说谎 / uncompressed_size 说谎 */
    ASSERT(r7_build_chunk_file(path, "", 0, 1, 1, 0, 0) == 0, "build nested");
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1 && seen == 0, "nested seen=%d rc=%d", seen, rc);
    ASSERT(r7_build_chunk_file(path, "", 0, 1, 2, 0, 0) == 0, "build unk");
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1 && seen == 0, "unknown inner seen=%d rc=%d", seen, rc);
    ASSERT(r7_build_chunk_file(path, "", 0, 1, 3, 0, 0) == 0, "build window");
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1, "time window lie rc=%d seen=%d", rc, seen);
    ASSERT(r7_build_chunk_file(path, "", 0, 1, 0, 1, 0) == 0, "build size");
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1 && seen == 0, "uncomp size lie seen=%d rc=%d", seen, rc);

    /* R8: 内层 MessageIndex 垃圾拒绝（规范在 chunk 外） */
    ASSERT(r7_build_chunk_file(path, "", 0, 1, 4, 0, 0) == 0, "build inner mi");
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1, "inner message index rc=%d seen=%d", rc, seen);
    reader = mcap_reader_open_strict(path);
    ASSERT(reader == NULL, "strict must reject inner message index");
    if (reader) mcap_reader_close(reader);
    /* R8: 内层尾随垃圾 -1 后重试锁存，不走干净 EOF */
    ASSERT(r7_build_chunk_file(path, "", 0, 1, 5, 0, 0) == 0, "build trailing");
    reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "trailing chunk opens");
    seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    ASSERT(rc == -1 && seen == 2, "trailing seen=%d rc=%d", seen, rc);
    rc = mcap_reader_next(reader, &msg);
    ASSERT(rc == -1, "trailing retry must stay -1 rc=%d", rc);
    mcap_reader_close(reader);
    /* R8: 时间窗 0/0 配非零 log_time 是说谎，拒绝 */
    ASSERT(r7_build_chunk_file(path, "", 0, 1, 6, 0, 0) == 0, "build window00");
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1 && seen == 0, "window 0/0 seen=%d rc=%d", seen, rc);
    /* R8: uncompressed_crc=0 按规范未提供，照常交付（外层双
     * CRC 仍真，strict 亦接受） */
    ASSERT(r7_build_chunk_file(path, "", 0, 1, 7, 0, 0) == 0, "build crc0");
    rc = streaming_rc(path, &seen);
    ASSERT(rc == 0 && seen == 2, "crc0 streaming seen=%d rc=%d", seen, rc);
    reader = mcap_reader_open_strict(path);
    ASSERT(reader != NULL, "strict accepts chunk crc=0 (outer CRCs)");
    if (reader) mcap_reader_close(reader);

    /* R9: EOF 终态锁存——干净播完后重试恒 0，不改判损坏；
     * seek_start 清锁存可重播 */
    ASSERT(r7_build_chunk_file(path, "", 0, 1, 0, 0, 0) == 0, "build eof");
    reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "eof file opens");
    seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    ASSERT(rc == 0 && seen == 2, "eof seen=%d rc=%d", seen, rc);
    rc = mcap_reader_next(reader, &msg);
    ASSERT(rc == 0, "eof retry must stay 0 rc=%d err=%s", rc,
           mcap_reader_last_error(reader));
    rc = mcap_reader_next(reader, &msg);
    ASSERT(rc == 0, "eof retry2 must stay 0 rc=%d", rc);
    ASSERT(mcap_reader_seek_start(reader) == 0, "seek clears eof");
    seen = 0;
    while ((rc = mcap_reader_next(reader, &msg)) == 1) seen++;
    ASSERT(rc == 0 && seen == 2, "eof replay seen=%d rc=%d", seen, rc);
    mcap_reader_close(reader);

    /* R9: zstd 能力查询与宏一致（CI 断言面，不靠条件分支测绿） */
#if defined(FLOWENGINE_USE_ZSTD)
    ASSERT(mcap_reader_zstd_supported() == 1, "zstd capability on");
#else
    ASSERT(mcap_reader_zstd_supported() == 0, "zstd capability off");
#endif

    /* R9: 说谎索引（双 CRC 重算真）strict 交付前拒绝、流式 -1。
     * MessageIndex 垃圾在 chunk 后：流式已交付 2 条后 -1。 */
    ASSERT(r7_build_chunk_file(path, "", 0, 1, 0, 0, 1) == 0, "build mi lie");
    rc = streaming_rc(path, &seen);
    ASSERT(rc == -1 && seen == 2, "mi lie streaming seen=%d rc=%d", seen, rc);
    reader = mcap_reader_open_strict(path);
    ASSERT(reader == NULL, "strict must reject lying message index");
    if (reader) mcap_reader_close(reader);
    /* ChunkIndex offset/尺寸说谎、SummaryOffset 说谎同口径；
     * R10: 组长过短/过长、Metadata/AttachmentIndex 假目标与
     * name 说谎同口径（旧形态只验区间+首字节时照常过 strict）；
     * R11: 重复 SummaryOffset（N 条同组重扫二次方形态在第二条
     * 断）与空组 start 指 data 区（Footer 区间对账）同口径；
     * R12: footer summary_start/summary_offset_start 谎报与
     * 空组 start 恰指 SO 区（声明区间对真实边界对账）同口径 */
    for (int im = 2; im <= 16; im++) {
        if (im == 9) continue;
        ASSERT(r7_build_chunk_file(path, "", 0, 1, 0, 0, im) == 0,
               "build index lie %d", im);
        rc = streaming_rc(path, &seen);
        ASSERT(rc == -1, "index lie %d streaming rc=%d seen=%d",
               im, rc, seen);
        reader = mcap_reader_open_strict(path);
        ASSERT(reader == NULL, "strict must reject index lie %d", im);
        if (reader) mcap_reader_close(reader);
    }
    /* R10: MetadataIndex 真目标（opcode/总长/name 全对）照常接受 */
    ASSERT(r7_build_chunk_file(path, "", 0, 1, 0, 0, 9) == 0,
           "build metadata true");
    rc = streaming_rc(path, &seen);
    ASSERT(rc == 0 && seen == 2, "metadata true streaming rc=%d seen=%d",
           rc, seen);
    reader = mcap_reader_open_strict(path);
    ASSERT(reader != NULL, "strict must accept true metadata index");
    if (reader) mcap_reader_close(reader);
    PASS();
}

/* R10: 空文件 loop 不忙循环 + 多小 chunk 索引登记预算帽 */
static void test_r10_empty_loop_and_index_budget(void) {
    TEST("r10 empty loop returns, chunk index budget caps RSS");
    ensure_artifact_dir();
    const char* path = ARTIFACT_DIR "/r10.mcap";
    McapMessage msg;
    int rc, seen;

    /* 合法 0 消息文件（writer 直接 close）+ loop：单次 next 须
     * 返回 0（旧形态 Footer seek 后 continue 无限忙循环） */
    McapWriter* writer = mcap_writer_open(path, "x-json");
    ASSERT(writer != NULL, "empty writer open failed");
    ASSERT(mcap_writer_close(&writer) == 0, "empty writer close failed");
    McapReader* reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "empty file opens");
    reader->loop = 1;
    rc = mcap_reader_next(reader, &msg);
    ASSERT(rc == 0, "empty loop next must return 0, rc=%d err=%s", rc,
           mcap_reader_last_error(reader));
    rc = mcap_reader_next(reader, &msg);
    ASSERT(rc == 0, "empty loop retry must stay 0, rc=%d", rc);
    mcap_reader_close(reader);
    reader = mcap_reader_open_strict(path);
    ASSERT(reader != NULL, "strict accepts empty file");
    if (reader) {
        reader->loop = 1;
        ASSERT(mcap_reader_next(reader, &msg) == 0,
               "strict empty loop returns 0");
        mcap_reader_close(reader);
    }

    /* crafted 多空 chunk：300k 个 49B 空 chunk 记录（约 15MB），
     * 索引登记预算 16MiB 须显式拒绝点名，不放大成无界 RSS
     * （旧形态 200k/9.8MB 输入 RSS 147MB）。流式与 strict 同口径。 */
    FILE* fp = fopen(path, "wb");
    ASSERT(fp != NULL, "create many-chunk failed");
    fwrite("\x89MCAP0\r\n", 1, 8, fp);
    R7Buf header = {{0}, 0};
    r7_str(&header, "x-json"); r7_str(&header, "r10-test");
    R7Buf f = {{0}, 0};
    r7_record(&f, 1, &header);
    fwrite(f.buf, 1, f.len, fp);
    /* 空 chunk payload: start/end/uncomp u64*3 + crc u32 +
     * compression str("") + records_len u64 = 40B，记录 49B */
    uint8_t chunk_rec[49];
    memset(chunk_rec, 0, sizeof(chunk_rec));
    chunk_rec[0] = 6;
    uint64_t plen = 40;
    memcpy(chunk_rec + 1, &plen, 8);
    const int n_chunks = 300000;
    for (int i = 0; i < n_chunks; i++)
        ASSERT(fwrite(chunk_rec, 1, sizeof(chunk_rec), fp) ==
               sizeof(chunk_rec), "write chunk %d", i);
    /* DataEnd/Statistics/Footer：CRC 清零形态（流式等级 none），
     * 预算拒绝发生在 chunk 登记期，先于 Footer 对账 */
    R7Buf tail = {{0}, 0};
    R7Buf data_end = {{0}, 0};
    r7_u32(&data_end, 0);
    r7_record(&tail, 15, &data_end);
    size_t summary_start = 8 + f.len +
        (size_t)n_chunks * sizeof(chunk_rec) + 13;
    R7Buf stats = {{0}, 0};
    r7_u64(&stats, 0); r7_u16(&stats, 0); r7_u32(&stats, 0);
    r7_u32(&stats, 0); r7_u32(&stats, 0);
    r7_u32(&stats, (uint32_t)n_chunks);
    r7_u64(&stats, 0); r7_u64(&stats, 0); r7_u32(&stats, 0);
    r7_record(&tail, 11, &stats);
    R7Buf footer = {{0}, 0};
    r7_u64(&footer, summary_start);
    r7_u64(&footer, 0);  /* 无 SummaryOffset 记录，声明须为 0 */
    r7_u32(&footer, 0);
    r7_record(&tail, 2, &footer);
    r7_put(&tail, "\x89MCAP0\r\n", 8);
    ASSERT(fwrite(tail.buf, 1, tail.len, fp) == tail.len &&
           fclose(fp) == 0, "write tail failed");
    reader = mcap_reader_open(path);
    ASSERT(reader != NULL, "many-chunk file opens");
    rc = mcap_reader_next(reader, &msg);
    ASSERT(rc == -1 &&
           strstr(mcap_reader_last_error(reader), "budget") != NULL,
           "many-chunk must budget-reject rc=%d err=%s", rc,
           mcap_reader_last_error(reader));
    mcap_reader_close(reader);
    reader = mcap_reader_open_strict(path);
    ASSERT(reader == NULL, "strict must budget-reject many-chunk");
    if (reader) mcap_reader_close(reader);
    (void)seen;
    PASS();
}

int main(void) {
    cleanup_artifacts();
    ensure_artifact_dir();
    test_replay_window_and_filter();
    test_replay_loop_order();
    test_replay_rate_timing();
    test_replay_nonmonotonic_ts();
    test_replay_large_payload();
    test_replay_ipc_transport_boundary();
    test_flowctl_play_validation();
    test_index_roundtrip_and_counts();
    test_truncated_and_corrupt_bag_rejected();
#if !defined(_WIN32)
    test_write_failure_dev_full();
#endif
    test_mcap_roundtrip_and_truncation();
    test_empty_bag_roundtrip();
    test_payload_and_header_forgery_rejected();
    test_dropped_close_nonzero_salvage_readable();
#if !defined(_WIN32)
    test_write_error_salvage_prefix();
#endif
    test_mcap_unsupported_and_trailing();
    test_mcap_legacy_and_big_message();
    test_index_overflow_partial_flagged();
    test_type_conflict_partial_roundtrip();
    test_integrity_levels_and_strict();
    test_index_semantic_forgery_rejected();
    test_mcap_standard_framing_and_crc();
    test_bag_type_and_duration_forgery_rejected();
    test_flowctl_check_exit_codes();
    test_mcap_strict_preverify();
    test_r5_strict_snapshot_and_defaults();
    test_r6_streaming_partition_and_snapshot64();
    test_r7_mcap_chunk_boundary();
    test_r10_empty_loop_and_index_budget();
    cleanup_artifacts();

    if (g_failed != 0) {
        fprintf(stderr, "bag replay tests failed: %d\n", g_failed);
        return 1;
    }
    printf("bag replay tests passed: %d\n", g_passed);
    return 0;
}
