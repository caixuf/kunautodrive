/**
 * test_new_modules.c — 新增模块单元测试（Task Manager / IPC / Discovery / Bag / FlowRegistry）
 *
 * 与 test_modules.c 分开编译，避免链接时与 message_bus 的符号冲突。
 * 编译为 C（非 CXX），保持与核心库一致的 ABI。
 */

#include "serializer.h"
#include "state_machine.h"
#include "message_bus.h"
#include "adas_msgs_gen.h"
#include "radar_model.h"
#include "error_codes.h"
#include "task_manager.h"
#include "ipc_channel.h"
#include "discovery.h"
#include "bag.h"
#include "flow_registry.h"
#include "param_registry.h"
#include "param_bridge.h"
#include "config_manager.h"
#include "msg_schema.h"
#include "auto_tuner.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <dirent.h>
#include <cjson/cJSON.h>

/* ── 测试宏 ─────────────────────────────────────────────── */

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

#define ASSERT_EQ(a, b, fmt, ...) \
    do { \
        int _a = (int)(a); \
        int _b = (int)(b); \
        if (_a != _b) { FAIL(fmt " (%d vs %d)", ##__VA_ARGS__, _a, _b); return; } \
    } while (0)

/* ── 辅助变量 ────────────────────────────────────────────── */

/* Minimal vtable for test tasks (task_base_init requires non-NULL vtable) */
static const TaskInterface g_test_vtable = {0}; /* all NULL — stub does nothing */

/* ── 辅助类型 ────────────────────────────────────────────── */

typedef struct {
    pthread_mutex_t m;
    int count;
    int max_val;
    int slow_us;
} BusCounter;

static void bus_counter_cb(const Message* msg, void* ud) {
    BusCounter* c = (BusCounter*)ud;
    int val = 0;
    if (msg->data_size >= sizeof(int)) memcpy(&val, msg->data, sizeof(int));
    if (c->slow_us > 0) usleep((unsigned int)c->slow_us);
    pthread_mutex_lock(&c->m);
    c->count++;
    if (val > c->max_val) c->max_val = val;
    pthread_mutex_unlock(&c->m);
}

/* ══════════════════════════════════════════════════════════ */
/* Message Bus — Basic                                        */
/* ══════════════════════════════════════════════════════════ */

static void test_bus_pub_sub_basic(void) {
    TEST("bus basic pub/sub");
    MessageBus* bus = message_bus_create("test_basic");
    ASSERT(bus != NULL, "bus create failed");

    BusCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0 };
    message_bus_subscribe(bus, "t/basic", bus_counter_cb, &c);

    int val = 42;
    message_bus_publish(bus, "t/basic", "tester", &val, sizeof(val));
    usleep(50000);

    ASSERT(c.count == 1, "expected 1 message, got %d", c.count);
    ASSERT(c.max_val == 42, "expected payload 42, got %d", c.max_val);

    message_bus_destroy(bus);
    PASS();
}

static void test_bus_pub_sub_multi(void) {
    TEST("bus pub/sub multiple topics");
    MessageBus* bus = message_bus_create("test_multi");
    BusCounter ca = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0 };
    BusCounter cb = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0 };
    message_bus_subscribe(bus, "t/a", bus_counter_cb, &ca);
    message_bus_subscribe(bus, "t/b", bus_counter_cb, &cb);

    int v = 1;
    message_bus_publish(bus, "t/a", "tester", &v, sizeof(v));
    v = 2;
    message_bus_publish(bus, "t/b", "tester", &v, sizeof(v));
    usleep(50000);

    ASSERT(ca.count == 1, "topic a: expected 1, got %d", ca.count);
    ASSERT(cb.count == 1, "topic b: expected 1, got %d", cb.count);

    message_bus_destroy(bus);
    PASS();
}

static void test_bus_wildcard_subscribe(void) {
    TEST("bus wildcard subscribe matches all");
    MessageBus* bus = message_bus_create("test_wild");
    BusCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0 };
    message_bus_subscribe(bus, "*", bus_counter_cb, &c);

    int v = 1;
    message_bus_publish(bus, "t/x", "tester", &v, sizeof(v));
    message_bus_publish(bus, "t/y", "tester", &v, sizeof(v));
    usleep(50000);

    ASSERT(c.count == 2, "wildcard should receive 2, got %d", c.count);
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_list_topics(void) {
    TEST("bus list_topics returns topics");
    MessageBus* bus = message_bus_create("test_list");
    int v = 1;
    message_bus_publish(bus, "sensor/lidar", "tester", &v, sizeof(v));
    message_bus_publish(bus, "sensor/gps", "tester", &v, sizeof(v));
    usleep(50000);

    char topics[32][64];
    int n = message_bus_list_topics(bus, topics, 32);
    ASSERT(n >= 2, "expected >= 2 topics, got %d", n);

    int found_lidar = 0, found_gps = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(topics[i], "sensor/lidar") == 0) found_lidar = 1;
        if (strcmp(topics[i], "sensor/gps") == 0) found_gps = 1;
    }
    ASSERT(found_lidar && found_gps, "expected both lidar and gps topics");

    message_bus_destroy(bus);
    PASS();
}

static void test_bus_remap(void) {
    TEST("bus topic remap routes correctly");
    MessageBus* bus = message_bus_create("test_remap");
    BusCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0 };
    message_bus_subscribe(bus, "t/dst", bus_counter_cb, &c);
    message_bus_add_remap(bus, "t/src", "t/dst");

    int v = 7;
    message_bus_publish(bus, "t/src", "tester", &v, sizeof(v));
    usleep(50000);

    ASSERT(c.count == 1, "remap: expected 1 message on dst, got %d", c.count);
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_zero_copy_basic(void) {
    TEST("bus zero-copy publish delivers");
    MessageBus* bus = message_bus_create("test_zc");
    BusCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0 };
    message_bus_subscribe(bus, "t/zc", bus_counter_cb, &c);

    int v = 55;
    int delivered = message_bus_publish_zero_copy(bus, "t/zc", "tester", &v, sizeof(v));
    ASSERT(delivered >= 0, "zero-copy publish should succeed");

    usleep(50000);
    ASSERT(c.count == 1, "zero-copy: expected 1 delivery, got %d", c.count);
    ASSERT(c.max_val == 55, "zero-copy: expected payload 55, got %d", c.max_val);

    message_bus_destroy(bus);
    PASS();
}

typedef struct {
    pthread_mutex_t m;
    int delivered;
    int released;
    int value;
    Message retained;
} LoanedCounter;

static void loaned_bus_cb(const Message* msg, void* ud) {
    LoanedCounter* c = (LoanedCounter*)ud;
    int value = 0;
    memcpy(&value, message_bus_message_data(msg), sizeof(value));
    pthread_mutex_lock(&c->m);
    message_bus_copy_message(&c->retained, msg);
    c->value = value;
    c->delivered++;
    pthread_mutex_unlock(&c->m);
}

static void loaned_release_cb(void* data, void* ud) {
    LoanedCounter* c = (LoanedCounter*)ud;
    free(data);
    pthread_mutex_lock(&c->m);
    c->released++;
    pthread_mutex_unlock(&c->m);
}

static void test_bus_loaned_async(void) {
    TEST("bus async loaned payload");
    MessageBus* bus = message_bus_create("test_loaned");
    LoanedCounter c = { .m = PTHREAD_MUTEX_INITIALIZER };
    message_bus_subscribe(bus, "t/loaned", loaned_bus_cb, &c);

    int* value = (int*)malloc(sizeof(*value));
    ASSERT(value != NULL, "loaned allocation failed");
    *value = 73;
    ASSERT(message_bus_publish_loaned(bus, "t/loaned", "tester",
                                     value, sizeof(*value),
                                     loaned_release_cb, &c) == 0,
           "loaned publish failed");
    usleep(50000);

    pthread_mutex_lock(&c.m);
    int delivered = c.delivered;
    int released = c.released;
    int received = c.value;
    int retained = 0;
    memcpy(&retained, message_bus_message_data(&c.retained), sizeof(retained));
    pthread_mutex_unlock(&c.m);
    ASSERT(delivered == 1, "loaned: expected 1 delivery, got %d", delivered);
    ASSERT(released == 1, "loaned: expected 1 release, got %d", released);
    ASSERT(received == 73, "loaned: expected payload 73, got %d", received);
    ASSERT(retained == 73, "loaned: retained copy expected 73, got %d", retained);
    ASSERT(c.retained._loaned_data == NULL, "loaned: retained copy must own payload");

    message_bus_destroy(bus);
    PASS();
}

static void test_message_data_invalid_shm_ref(void) {
    TEST("message_data rejects unresolved SHM_REF (no 4KB fallback)");
    Message m;
    memset(&m, 0, sizeof(m));
    m.payload_kind = MSG_PAYLOAD_SHM_REF;
    m.data_size = 10000;
    m._shm_ptr = NULL;
    ASSERT(message_bus_message_data(&m) == NULL,
           "unresolved SHM_REF must not fall back to the 4KB inline array");

    Message loaned;
    memset(&loaned, 0, sizeof(loaned));
    loaned.payload_kind = MSG_PAYLOAD_LOANED;
    loaned.data_size = 10000;
    loaned._loaned_data = NULL;
    ASSERT(message_bus_message_data(&loaned) == NULL,
           "released LOANED payload must report no payload");
    PASS();
}

static void race_cb(const Message* msg, void* ud) { (void)msg; (void)ud; }

static void* race_sub_thread(void* arg) {
    MessageBus* bus = (MessageBus*)arg;
    for (int i = 0; i < 500; i++) {
        if (message_bus_subscribe(bus, "race/trigger", race_cb, NULL) == 0)
            message_bus_unsubscribe(bus, "race/trigger", race_cb);
    }
    return NULL;
}

static void* race_pub_thread(void* arg) {
    MessageBus* bus = (MessageBus*)arg;
    int value = 1;
    for (int i = 0; i < 64; i++) {
        char topic[MSG_BUS_MAX_TOPIC_LEN];
        snprintf(topic, sizeof(topic), "race/new/%d", i);
        message_bus_publish(bus, topic, "race", &value, sizeof(value));
        message_bus_publish(bus, "race/trigger", "race", &value, sizeof(value));
    }
    return NULL;
}

static void test_bus_subscribe_publish_race(void) {
    TEST("bus concurrent subscribe + new-topic publish (lock-order deadlock)");
    MessageBus* bus = message_bus_create("race_bus");
    ASSERT(bus != NULL, "bus create failed");
    pthread_t sub_t, pub_t;
    pthread_create(&sub_t, NULL, race_sub_thread, bus);
    pthread_create(&pub_t, NULL, race_pub_thread, bus);
    /* If the old topic_mutex -> subs_seq spin / sub_mutex -> topic_mutex
     * inversion returns, this alarm turns the hang into a test failure. */
    alarm(10);
    pthread_join(sub_t, NULL);
    pthread_join(pub_t, NULL);
    alarm(0);
    message_bus_destroy(bus);
    PASS();
}

static void echo_service_handler(const Message* req, Message* reply, void* user_data) {
    (void)user_data;
    snprintf(reply->topic, 64, "%s", req->topic);
    reply->data_size = req->data_size;
    if (req->data_size > 0) memcpy(reply->data, req->data, req->data_size);
}

static void test_bus_req_reply(void) {
    TEST("bus req/reply round-trip");
    MessageBus* bus = message_bus_create("test_req");
    ASSERT(bus != NULL, "bus create failed");

    message_bus_register_service(bus, "svc/echo", echo_service_handler, NULL);

    int req_val = 99;
    Message reply;
    memset(&reply, 0, sizeof(reply));
    int rc = message_bus_request(bus, "svc/echo", "caller",
                                  &req_val, sizeof(req_val), &reply, 2000);
    ASSERT_EQ(rc, 0, "request failed");
    ASSERT(reply.data_size == sizeof(req_val), "reply size mismatch");
    int rep_val = 0;
    memcpy(&rep_val, reply.data, sizeof(rep_val));
    ASSERT(rep_val == 99, "echo value mismatch: got %d", rep_val);

    message_bus_destroy(bus);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* ①b message_bus 硬伤负例（假成功/并发/生命周期）            */
/* ══════════════════════════════════════════════════════════ */

typedef struct {
    pthread_mutex_t m;
    pthread_cond_t  cv;
    int entered;
    int release;
    int count;
    char last_sender[MSG_BUS_MAX_SENDER_LEN];
    uint32_t last_size;
} BlockCtx;

static void block_cb(const Message* msg, void* ud) {
    BlockCtx* c = (BlockCtx*)ud;
    pthread_mutex_lock(&c->m);
    c->entered++;
    c->count++;
    snprintf(c->last_sender, sizeof(c->last_sender), "%s", msg->sender);
    c->last_size = msg->data_size;
    pthread_cond_broadcast(&c->cv);
    while (!c->release) pthread_cond_wait(&c->cv, &c->m);
    pthread_mutex_unlock(&c->m);
}

static void capture_cb(const Message* msg, void* ud) {
    BlockCtx* c = (BlockCtx*)ud;
    pthread_mutex_lock(&c->m);
    c->entered++;
    c->count++;
    snprintf(c->last_sender, sizeof(c->last_sender), "%s", msg->sender);
    c->last_size = msg->data_size;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->m);
}

static void block_wait_entered(BlockCtx* c, int n) {
    pthread_mutex_lock(&c->m);
    while (c->entered < n) pthread_cond_wait(&c->cv, &c->m);
    pthread_mutex_unlock(&c->m);
}

static void block_release(BlockCtx* c) {
    pthread_mutex_lock(&c->m);
    c->release = 1;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->m);
}

#define BLOCK_CTX_INIT { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, \
                         0, 0, 0, "", 0 }

static void test_bus_reject_invalid(void) {
    TEST("bus rejects long/colliding topic, bad payload, unknown type");
    MessageBus* bus = message_bus_create("test_reject");
    ASSERT(bus != NULL, "bus create failed");
    BlockCtx c = BLOCK_CTX_INIT;
    /* 仅在第 64 字节后不同的两个 topic：旧实现截断碰撞误投 */
    char topic_a[80], topic_b[80];
    memset(topic_a, 'a', 70); topic_a[70] = 'A'; topic_a[71] = '\0';
    memset(topic_b, 'a', 70); topic_b[70] = 'B'; topic_b[71] = '\0';
    int v = 1;
    ASSERT_EQ(message_bus_publish(bus, topic_a, "t", &v, sizeof(v)),
              ERR_INVALID_PARAM, "long topic publish must reject");
    ASSERT_EQ(message_bus_subscribe(bus, topic_b, capture_cb, &c),
              ERR_INVALID_PARAM, "long topic subscribe must reject");
    ASSERT_EQ(message_bus_publish(bus, "*", "t", &v, sizeof(v)),
              ERR_INVALID_PARAM, "publish to wildcard must reject");
    ASSERT_EQ(message_bus_publish(bus, "", "t", &v, sizeof(v)),
              ERR_INVALID_PARAM, "empty topic must reject");
    ASSERT_EQ(message_bus_publish(bus, "t/ok", "t", NULL, 4),
              ERR_INVALID_PARAM, "NULL data with size must reject");
    ASSERT_EQ(message_bus_publish_typed(bus, "t/ok", "t", "NoSuchTypeXYZ",
                                        &v, sizeof(v)),
              ERR_NOT_FOUND, "unknown typed publish must not downgrade");
    char long_sender[80];
    memset(long_sender, 's', 70); long_sender[70] = '\0';
    ASSERT_EQ(message_bus_publish(bus, "t/ok", long_sender, &v, sizeof(v)),
              ERR_INVALID_PARAM, "long sender must reject");
    TopicQos bad_qos = { .reliability = (QosReliability)99, .depth = 8,
                         .policy = QOS_DROP_OLDEST, .transport = TRANSPORT_INTRA };
    ASSERT_EQ(message_bus_set_topic_qos(bus, "t/ok", &bad_qos),
              ERR_INVALID_PARAM, "invalid QoS enum must reject");
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_qos_drop_reports_error(void) {
    TEST("bus QoS drop reports error (publish/loaned/zero-copy)");
    MessageBus* bus = message_bus_create("test_qos_drop_err");
    TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = 1,
                   .policy = QOS_DROP_LATEST, .transport = TRANSPORT_INTRA };
    ASSERT_EQ(message_bus_set_topic_qos(bus, "t/full", &q), 0, "set qos");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/full", block_cb, &c);
    int v = 1;
    ASSERT_EQ(message_bus_publish(bus, "t/full", "t", &v, sizeof(v)), 0,
              "first publish");
    block_wait_entered(&c, 1);   /* 回调阻塞中，pending=1=depth */
    ASSERT_EQ(message_bus_publish(bus, "t/full", "t", &v, sizeof(v)),
              ERR_OVERFLOW, "DROP_LATEST must report, not fake success");

    LoanedCounter lc = { .m = PTHREAD_MUTEX_INITIALIZER };
    int* loaned = (int*)malloc(sizeof(int));
    *loaned = 9;
    ASSERT_EQ(message_bus_publish_loaned(bus, "t/full", "t", loaned,
                                         sizeof(int), loaned_release_cb, &lc),
              ERR_OVERFLOW, "loaned QoS drop must report error");
    pthread_mutex_lock(&lc.m);
    int released = lc.released;
    pthread_mutex_unlock(&lc.m);
    ASSERT_EQ(released, 0, "failed loaned must not be released by bus");
    free(loaned);   /* 所有权仍归调用方 */

    ASSERT(message_bus_publish_zero_copy(bus, "t/full", "t", &v, sizeof(v)) < 0,
           "zero-copy copy-path drop must report error");
    block_release(&c);
    message_bus_destroy(bus);
    PASS();
}

typedef struct {
    MessageBus* bus;
    const char* topic;
    MessageCallback cb;
    void* ud;
    int rc;
    volatile int done;
} UnsubArg;

static void* unsub_thread(void* arg) {
    UnsubArg* a = (UnsubArg*)arg;
    a->rc = message_bus_unsubscribe(a->bus, a->topic, a->cb);
    a->done = 1;
    return NULL;
}

static void test_bus_unsubscribe_waits_inflight(void) {
    TEST("bus unsubscribe waits for in-flight callback");
    MessageBus* bus = message_bus_create("test_unsub_wait");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/block", block_cb, &c);
    int v = 1;
    message_bus_publish(bus, "t/block", "t", &v, sizeof(v));
    block_wait_entered(&c, 1);

    UnsubArg a = { bus, "t/block", block_cb, &c, -99, 0 };
    pthread_t th;
    pthread_create(&th, NULL, unsub_thread, &a);
    usleep(100000);
    ASSERT(!a.done, "unsubscribe returned while callback in flight");
    block_release(&c);
    pthread_join(th, NULL);
    ASSERT_EQ(a.rc, 0, "unsubscribe rc");
    message_bus_publish(bus, "t/block", "t", &v, sizeof(v));
    usleep(50000);
    pthread_mutex_lock(&c.m);
    int count = c.count;
    pthread_mutex_unlock(&c.m);
    ASSERT_EQ(count, 1, "no delivery after unsubscribe");
    message_bus_destroy(bus);
    PASS();
}

static void zc_block_cb(const char* topic, const char* sender, uint32_t id,
                        uint64_t ts, const void* data, uint32_t size,
                        void* ud) {
    (void)topic; (void)sender; (void)id; (void)ts; (void)data; (void)size;
    BlockCtx* c = (BlockCtx*)ud;
    pthread_mutex_lock(&c->m);
    c->entered++;
    c->count++;
    pthread_cond_broadcast(&c->cv);
    while (!c->release) pthread_cond_wait(&c->cv, &c->m);
    pthread_mutex_unlock(&c->m);
}

typedef struct {
    MessageBus* bus;
    int rc;
    volatile int done;
} ZcArg;

static void* zc_publish_thread(void* arg) {
    ZcArg* a = (ZcArg*)arg;
    int v = 3;
    a->rc = message_bus_publish_zero_copy(a->bus, "t/zcblock", "t",
                                         &v, sizeof(v));
    a->done = 1;
    return NULL;
}

static void* zc_unsub_thread(void* arg) {
    ZcArg* a = (ZcArg*)arg;
    a->rc = message_bus_unsubscribe_zero_copy(a->bus, "t/zcblock",
                                             zc_block_cb);
    a->done = 1;
    return NULL;
}

static void test_bus_zc_unsubscribe_waits(void) {
    TEST("bus zero-copy unsubscribe waits for in-flight callback");
    MessageBus* bus = message_bus_create("test_zc_unsub_wait");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe_zero_copy(bus, "t/zcblock", zc_block_cb, &c);
    ZcArg pub = { bus, -99, 0 }, unsub = { bus, -99, 0 };
    pthread_t pub_th, unsub_th;
    pthread_create(&pub_th, NULL, zc_publish_thread, &pub);
    block_wait_entered(&c, 1);
    pthread_create(&unsub_th, NULL, zc_unsub_thread, &unsub);
    usleep(100000);
    ASSERT(!unsub.done, "zc unsubscribe returned while callback in flight");
    block_release(&c);
    pthread_join(pub_th, NULL);
    pthread_join(unsub_th, NULL);
    ASSERT_EQ(unsub.rc, 0, "zc unsubscribe rc");
    message_bus_destroy(bus);
    PASS();
}

static void svc_echo2(const Message* req, Message* reply, void* ud) {
    (void)ud;
    reply->data_size = req->data_size;
    if (req->data_size > 0) memcpy(reply->data, req->data, req->data_size);
}

static void svc_register_other(const Message* req, Message* reply, void* ud) {
    MessageBus* bus = (MessageBus*)ud;
    (void)req;
    /* handler 内注册/注销服务：旧实现持 svc_mutex 调用 handler 必死锁 */
    message_bus_register_service(bus, "svc/b", svc_echo2, NULL);
    message_bus_unregister_service(bus, "svc/a");
    reply->data_size = 0;
}

static void svc_oversize_reply(const Message* req, Message* reply, void* ud) {
    (void)req; (void)ud;
    reply->data_size = MSG_INLINE_MAX_SIZE + 100;   /* 非法产出 */
}

static void test_bus_service_lifecycle(void) {
    TEST("bus service: no-service fast fail, handler reentrancy, bad reply");
    MessageBus* bus = message_bus_create("test_svc_life");
    Message reply;
    int v = 5;
    ASSERT_EQ(message_bus_request(bus, "svc/none", "t", &v, sizeof(v),
                                  &reply, 5000),
              ERR_NOT_FOUND, "no service must fail fast, not timeout");
    ASSERT_EQ(message_bus_register_service(bus, "svc/a", svc_register_other,
                                           bus),
              0, "register a");
    ASSERT_EQ(message_bus_register_service(bus, "svc/a", svc_echo2, NULL),
              ERR_BUSY, "duplicate register must report");
    ASSERT_EQ(message_bus_request(bus, "svc/a", "t", &v, sizeof(v),
                                  &reply, 2000),
              0, "request a (handler registers b, unregisters a)");
    ASSERT_EQ(message_bus_request(bus, "svc/b", "t", &v, sizeof(v),
                                  &reply, 2000),
              0, "request b registered from handler");
    int got = 0;
    memcpy(&got, reply.data, sizeof(got));
    ASSERT_EQ(got, 5, "echo payload");
    ASSERT_EQ(message_bus_request(bus, "svc/a", "t", &v, sizeof(v),
                                  &reply, 2000),
              ERR_NOT_FOUND, "a unregistered itself");
    message_bus_register_service(bus, "svc/bad", svc_oversize_reply, NULL);
    ASSERT_EQ(message_bus_request(bus, "svc/bad", "t", &v, sizeof(v),
                                  &reply, 2000),
              ERR_INTERNAL, "oversize reply must not reach requester");
    ASSERT_EQ(message_bus_request(bus, "svc/b", "t", NULL, 4, &reply, 100),
              ERR_INVALID_PARAM, "NULL data with size must reject");
    message_bus_destroy(bus);
    PASS();
}

static void svc_block(const Message* req, Message* reply, void* ud) {
    BlockCtx* c = (BlockCtx*)ud;
    (void)req;
    pthread_mutex_lock(&c->m);
    c->entered++;
    pthread_cond_broadcast(&c->cv);
    while (!c->release) pthread_cond_wait(&c->cv, &c->m);
    pthread_mutex_unlock(&c->m);
    reply->data_size = 0;
}

typedef struct {
    MessageBus* bus;
    int rc;
    volatile int done;
} ReqArg;

static void* request_thread(void* arg) {
    ReqArg* a = (ReqArg*)arg;
    Message reply;
    int v = 1;
    a->rc = message_bus_request(a->bus, "svc/block", "t", &v, sizeof(v),
                                &reply, 0 /* 永不超时 */);
    a->done = 1;
    return NULL;
}

static void* destroy_thread(void* arg) {
    ReqArg* a = (ReqArg*)arg;
    message_bus_destroy(a->bus);
    a->done = 1;
    return NULL;
}

static void test_bus_destroy_wakes_request(void) {
    TEST("bus destroy wakes request waiter and rejects new publish");
    MessageBus* bus = message_bus_create("test_destroy_wake");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_register_service(bus, "svc/block", svc_block, &c);
    ReqArg req = { bus, -99, 0 }, dst = { bus, 0, 0 };
    pthread_t req_th, dst_th;
    pthread_create(&req_th, NULL, request_thread, &req);
    block_wait_entered(&c, 1);
    pthread_create(&dst_th, NULL, destroy_thread, &dst);
    pthread_join(req_th, NULL);   /* destroy 必须唤醒永等请求 */
    ASSERT_EQ(req.rc, ERR_BUSY, "request aborted by destroy");
    int v = 1;
    ASSERT_EQ(message_bus_publish(bus, "t/late", "t", &v, sizeof(v)),
              ERR_BUSY, "publish during destroy must reject");
    ASSERT(!dst.done, "destroy must wait blocked handler via join");
    block_release(&c);
    pthread_join(dst_th, NULL);
    PASS();
}

static void test_bus_sender_not_stale(void) {
    TEST("bus NULL sender does not inherit pooled message sender");
    MessageBus* bus = message_bus_create("test_sender");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/sender", capture_cb, &c);
    int v = 1;
    message_bus_publish(bus, "t/sender", "alice", &v, sizeof(v));
    block_wait_entered(&c, 1);
    message_bus_publish(bus, "t/sender", NULL, &v, sizeof(v));
    block_wait_entered(&c, 2);
    pthread_mutex_lock(&c.m);
    char sender[MSG_BUS_MAX_SENDER_LEN];
    snprintf(sender, sizeof(sender), "%s", c.last_sender);
    pthread_mutex_unlock(&c.m);
    ASSERT(sender[0] == '\0', "NULL sender delivered as '%s'", sender);
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_slot_reuse_cycles(void) {
    TEST("bus service/zc/remap slots reusable across cycles");
    MessageBus* bus = message_bus_create("test_slot_reuse");
    BlockCtx c = BLOCK_CTX_INIT;
    for (int i = 0; i < 100; i++) {
        ASSERT_EQ(message_bus_register_service(bus, "svc/cycle",
                                               svc_echo2, NULL),
                  0, "register cycle %d", i);
        ASSERT_EQ(message_bus_unregister_service(bus, "svc/cycle"), 0,
                  "unregister cycle %d", i);
    }
    for (int i = 0; i < 300; i++) {
        ASSERT_EQ(message_bus_subscribe_zero_copy(bus, "t/cycle",
                                                  zc_block_cb, &c),
                  0, "zc subscribe cycle %d", i);
        ASSERT_EQ(message_bus_unsubscribe_zero_copy(bus, "t/cycle",
                                                    zc_block_cb),
                  0, "zc unsubscribe cycle %d", i);
    }
    for (int i = 0; i < 50; i++) {
        ASSERT_EQ(message_bus_add_remap(bus, "t/from", "t/to"), 0,
                  "remap add cycle %d", i);
        ASSERT_EQ(message_bus_remove_remap(bus, "t/from"), 0,
                  "remap remove cycle %d", i);
    }
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_pending_accounting(void) {
    TEST("bus pending accounting balances under DROP_LATEST burst");
    MessageBus* bus = message_bus_create("test_pending");
    TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = 4,
                   .policy = QOS_DROP_LATEST, .transport = TRANSPORT_INTRA };
    message_bus_set_topic_qos(bus, "t/burst", &q);
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/burst", capture_cb, &c);
    int successes = 0;
    for (int i = 0; i < 200; i++) {
        if (message_bus_publish(bus, "t/burst", "t", &i, sizeof(i)) == 0)
            successes++;
    }
    usleep(300000);
    TopicStats st;
    ASSERT_EQ(message_bus_get_topic_stats(bus, "t/burst", &st), 0, "stats");
    ASSERT_EQ(message_bus_topic_pending(bus, "t/burst"), 0,
              "pending must drain to 0 (no underflow wedge)");
    ASSERT_EQ((int)st.publish_count, successes, "publish_count");
    ASSERT_EQ((int)st.deliver_count, successes, "deliver_count");
    ASSERT_EQ((int)st.drop_count, 200 - successes, "drop_count");
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_loan_commit_accounting(void) {
    TEST("bus loan_commit accounted, invalid ref/type rejected");
    MessageBus* bus = message_bus_create("test_loan_commit");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/loan", capture_cb, &c);
    ShmPayloadRef ref;
    void* ptr = NULL;
    ASSERT_EQ(message_bus_loan_begin(bus, 8192, &ref, &ptr), 0, "loan begin");
    memset(ptr, 0x5A, 8192);
    ASSERT_EQ(message_bus_loan_commit(bus, "t/loan", "t", NULL, &ref, ptr,
                                      8192),
              0, "loan commit");
    block_wait_entered(&c, 1);
    pthread_mutex_lock(&c.m);
    uint32_t size = c.last_size;
    pthread_mutex_unlock(&c.m);
    ASSERT_EQ((int)size, 8192, "delivered size");
    usleep(50000);
    TopicStats st;
    ASSERT_EQ(message_bus_get_topic_stats(bus, "t/loan", &st), 0, "stats");
    ASSERT_EQ((int)st.publish_count, 1, "loan_commit publish_count");
    ASSERT_EQ(message_bus_topic_pending(bus, "t/loan"), 0, "pending drains");

    ShmPayloadRef bad_ref;
    memset(&bad_ref, 0, sizeof(bad_ref));
    bad_ref.size = 16;
    char dummy[16] = {0};
    ASSERT_EQ(message_bus_loan_commit(bus, "t/loan", "t", NULL, &bad_ref,
                                      dummy, 16),
              ERR_INVALID_PARAM, "forged ref must reject");
    ShmPayloadRef ref2;
    void* ptr2 = NULL;
    ASSERT_EQ(message_bus_loan_begin(bus, 64, &ref2, &ptr2), 0, "loan2");
    ASSERT_EQ(message_bus_loan_commit(bus, "t/loan", "t", "NoSuchTypeXYZ",
                                      &ref2, ptr2, 64),
              ERR_NOT_FOUND, "unknown loan type must reject");
    message_bus_destroy(bus);
    PASS();
}


/* ── R2 负例：并发真实模式（两席亲跑形态）────────────────── */

typedef struct {
    MessageBus* bus;
    pthread_barrier_t* barrier;
    int rc;
} BurstArg;

static void* burst_publish_thread(void* arg) {
    BurstArg* a = (BurstArg*)arg;
    static char payload[4000];
    pthread_barrier_wait(a->barrier);
    a->rc = message_bus_publish(a->bus, "t/burstq", "t", payload,
                                sizeof(payload));
    return NULL;
}

static void test_bus_qos_concurrent_reservation(void) {
    TEST("bus QoS depth holds under 32 concurrent publishers");
    MessageBus* bus = message_bus_create("test_qos_conc");
    TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = 4,
                   .policy = QOS_DROP_LATEST, .transport = TRANSPORT_INTRA };
    ASSERT_EQ(message_bus_set_topic_qos(bus, "t/burstq", &q), 0, "set qos");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/burstq", block_cb, &c);
    int v = 1;
    ASSERT_EQ(message_bus_publish(bus, "t/burstq", "t", &v, sizeof(v)), 0,
              "first publish");
    block_wait_entered(&c, 1);   /* 回调阻塞，pending=1，depth=4 */
    enum { N = 32 };
    pthread_barrier_t barrier;
    pthread_barrier_init(&barrier, NULL, N);
    BurstArg args[N];
    pthread_t ths[N];
    for (int i = 0; i < N; i++) {
        args[i] = (BurstArg){ bus, &barrier, -99 };
        pthread_create(&ths[i], NULL, burst_publish_thread, &args[i]);
    }
    int successes = 0;
    for (int i = 0; i < N; i++) {
        pthread_join(ths[i], NULL);
        if (args[i].rc == 0) successes++;
        else ASSERT_EQ(args[i].rc, ERR_OVERFLOW, "burst rc %d", i);
    }
    pthread_barrier_destroy(&barrier);
    ASSERT(successes <= 3,
           "depth=4 pending=1: at most 3 more may succeed, got %d",
           successes);
    ASSERT(message_bus_topic_pending(bus, "t/burstq") <= 4,
           "pending must not exceed depth");
    block_release(&c);
    for (int i = 0; i < 100 &&
         message_bus_topic_pending(bus, "t/burstq") != 0; i++)
        usleep(10000);
    ASSERT_EQ(message_bus_topic_pending(bus, "t/burstq"), 0,
              "pending drains after release");
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_loan_commit_forged_ptr(void) {
    TEST("bus loan_commit forged ptr rejected, real ptr delivered");
    MessageBus* bus = message_bus_create("test_loan_forged");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/loanf", capture_cb, &c);
    ShmPayloadRef ref;
    void* ptr = NULL;
    ASSERT_EQ(message_bus_loan_begin(bus, 8192, &ref, &ptr), 0, "loan begin");
    memset(ptr, 'A', 8192);
    static char forged[8192];
    memset(forged, 'S', sizeof(forged));
    ASSERT_EQ(message_bus_loan_commit(bus, "t/loanf", "t", NULL, &ref,
                                      forged, 8192),
              ERR_INVALID_PARAM, "true ref + forged ptr must reject");
    usleep(50000);
    pthread_mutex_lock(&c.m);
    int count = c.count;
    pthread_mutex_unlock(&c.m);
    ASSERT_EQ(count, 0, "forged payload must not be delivered");
    ASSERT_EQ(message_bus_loan_commit(bus, "t/loanf", "t", NULL, &ref, ptr,
                                      8192),
              0, "real ptr commit");
    block_wait_entered(&c, 1);
    message_bus_destroy(bus);
    PASS();
}


/* R3 负例：loan size 伪造 + DROP_OLDEST 硬帽（两席亲跑形态） */

static void test_bus_loan_commit_forged_size(void) {
    TEST("bus loan_commit forged ref.size rejected, retry ok");
    MessageBus* bus = message_bus_create("test_loan_fsize");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/loanfs", capture_cb, &c);
    ShmPayloadRef ref;
    void* ptr = NULL;
    ASSERT_EQ(message_bus_loan_begin(bus, 8192, &ref, &ptr), 0, "loan");
    memset(ptr, 'B', 8192);
    /* 伪造 size 放大 128 倍：旧实现 rc=0 投递 data_size=1MiB，
     * 消费者按 data_size 读出 8KB 分配之外。 */
    ShmPayloadRef forged = ref;
    forged.size = 1024u * 1024u;
    forged.seq_end += forged.size - ref.size;
    ASSERT_EQ(message_bus_loan_commit(bus, "t/loanfs", "t", NULL,
                                      &forged, ptr, forged.size),
              ERR_INVALID_PARAM, "forged size must reject");
    /* 只放大 actual_size（ref 不动）同样拒绝 */
    ASSERT_EQ(message_bus_loan_commit(bus, "t/loanfs", "t", NULL,
                                      &ref, ptr, 1024u * 1024u),
              ERR_INVALID_PARAM, "oversize actual must reject");
    usleep(50000);
    pthread_mutex_lock(&c.m);
    int count = c.count;
    pthread_mutex_unlock(&c.m);
    ASSERT_EQ(count, 0, "forged size must not be delivered");
    /* 拒绝后真 size 仍可提交（claim 退回待 commit） */
    ASSERT_EQ(message_bus_loan_commit(bus, "t/loanfs", "t", NULL,
                                      &ref, ptr, 8192),
              0, "real commit after rejects");
    block_wait_entered(&c, 1);
    /* 成功销账后重复 commit 同一 loan 拒绝 */
    ASSERT_EQ(message_bus_loan_commit(bus, "t/loanfs", "t", NULL,
                                      &ref, ptr, 8192),
              ERR_INVALID_PARAM, "double commit must reject");
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_drop_oldest_hard_cap(void) {
    TEST("bus DROP_OLDEST depth=1 hard cap, no over-reserve");
    MessageBus* bus = message_bus_create("test_drop_oldest_cap");
    TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = 1,
                   .policy = QOS_DROP_OLDEST,
                   .transport = TRANSPORT_INTRA };
    ASSERT_EQ(message_bus_set_topic_qos(bus, "t/docap", &q), 0, "qos");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/docap", block_cb, &c);
    int v = 1;
    ASSERT_EQ(message_bus_publish(bus, "t/docap", "t", &v, sizeof(v)),
              0, "first publish");
    block_wait_entered(&c, 1);  /* 回调阻塞：pending=1=depth 全在分发中 */
    /* 旧实现顺序 publish 全部 rc=0 超额入队，存活 depth+分发线程。
     * 硬帽口径：无可驱逐（全在回调中）立即 ERR_OVERFLOW。 */
    int successes = 0, overflows = 0;
    for (int i = 0; i < 20; i++) {
        int rc = message_bus_publish(bus, "t/docap", "t", &v, sizeof(v));
        if (rc == 0) successes++;
        else if (rc == ERR_OVERFLOW) overflows++;
    }
    ASSERT_EQ(successes, 0, "no over-reserve successes");
    ASSERT_EQ(overflows, 20, "all overflow explicitly");
    ASSERT_EQ(message_bus_topic_pending(bus, "t/docap"), 1,
              "pending stays at depth");
    block_release(&c);
    for (int i = 0; i < 100 &&
         message_bus_topic_pending(bus, "t/docap") != 0; i++)
        usleep(10000);
    ASSERT_EQ(message_bus_topic_pending(bus, "t/docap"), 0,
              "pending drains");
    /* 排空后恢复可发布（拒绝后仍可用） */
    ASSERT_EQ(message_bus_publish(bus, "t/docap", "t", &v, sizeof(v)),
              0, "publish after drain");
    message_bus_destroy(bus);
    PASS();
}


/* R4 负例：loan 销账 / topic 表满 / QoS timing 原子（两席亲跑形态） */

static void test_bus_loan_abort_recycles(void) {
    TEST("bus loan_abort recycles slots past 4096 abandons");
    MessageBus* bus = message_bus_create("test_loan_abort");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/loanabort", capture_cb, &c);
    /* 旧实现放弃不销账：4096 次 begin 不 commit 后永久 OVERFLOW。 */
    int failures = 0;
    for (int i = 0; i < 5000; i++) {
        ShmPayloadRef ref; void* ptr = NULL;
        if (message_bus_loan_begin(bus, 8192, &ref, &ptr) != 0) failures++;
        else if (message_bus_loan_abort(bus, &ref) != 0) failures++;
    }
    ASSERT_EQ(failures, 0, "5000 begin+abort cycles must all succeed");
    ShmPayloadRef ref; void* ptr = NULL;
    ASSERT_EQ(message_bus_loan_begin(bus, 8192, &ref, &ptr), 0,
              "begin still works after abandons");
    memset(ptr, 'C', 8192);
    ASSERT_EQ(message_bus_loan_commit(bus, "t/loanabort", "t", NULL,
                                      &ref, ptr, 8192),
              0, "commit after abandons delivered");
    block_wait_entered(&c, 1);
    ASSERT_EQ(message_bus_loan_abort(bus, &ref), ERR_NOT_FOUND,
              "abort after commit already settled");
    ASSERT_EQ(message_bus_loan_begin(bus, 8192, &ref, &ptr), 0, "begin2");
    ASSERT_EQ(message_bus_loan_abort(bus, &ref), 0, "abort once");
    ASSERT_EQ(message_bus_loan_abort(bus, &ref), ERR_NOT_FOUND,
              "double abort not found");
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_loan_expired_commit_consumes(void) {
    TEST("bus expired loan commit consumes slot, not retryable");
    MessageBus* bus = message_bus_create("test_loan_expired");
    ShmPayloadRef ref; void* ptr = NULL;
    ASSERT_EQ(message_bus_loan_begin(bus, 8192, &ref, &ptr), 0, "loan A");
    memset(ptr, 'D', 8192);
    /* 绕满 16MB arena 使 A 过期（2200*8192 > 16MB）。 */
    int failures = 0;
    for (int i = 0; i < 2200; i++) {
        ShmPayloadRef r2; void* p2 = NULL;
        if (message_bus_loan_begin(bus, 8192, &r2, &p2) != 0) failures++;
        else if (message_bus_loan_abort(bus, &r2) != 0) failures++;
    }
    ASSERT_EQ(failures, 0, "wrap-around begin+abort cycles");
    ASSERT_EQ(message_bus_loan_commit(bus, "t/loanexp", "t", NULL,
                                      &ref, ptr, 8192),
              ERR_INVALID_PARAM, "expired loan commit rejected");
    /* 终态失败已销账：再 abort 应 NOT_FOUND（旧实现退回待 commit，
     * abort 会成功且槽位此前一直被占）。 */
    ASSERT_EQ(message_bus_loan_abort(bus, &ref), ERR_NOT_FOUND,
              "expired commit already consumed slot");
    message_bus_destroy(bus);
    PASS();
}

static int g_loaned_release_calls;
static void counting_release(void* data, void* ud) {
    (void)data; (void)ud; g_loaned_release_calls++;
}
static int g_zc_calls;
static void counting_zc_cb(const char* topic, const char* sender,
                           uint32_t id, uint64_t ts, const void* data,
                           uint32_t size, void* ud) {
    (void)topic; (void)sender; (void)id; (void)ts; (void)data;
    (void)size; (void)ud; g_zc_calls++;
}

static void test_bus_topic_table_full_rejects(void) {
    TEST("bus topic table full rejects new topic publish paths");
    MessageBus* bus = message_bus_create("test_topic_full");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/full129", capture_cb, &c);
    message_bus_subscribe_zero_copy(bus, "t/full129", counting_zc_cb, NULL);
    g_zc_calls = 0; g_loaned_release_calls = 0;
    int v = 1, failures = 0;
    char topic[64];
    /* 128 个全显式 QoS：显式条目不回收，表满无候选才是拒绝形态
     * （空闲非显式条目回收形态见 test_bus_topic_recycle_idle）。 */
    TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = 0,
                   .policy = QOS_DROP_OLDEST, .deadline_ms = 0,
                   .lifespan_ms = 0, .transport = TRANSPORT_INTRA };
    for (int i = 0; i < 128; i++) {
        snprintf(topic, sizeof topic, "t/full%03d", i);
        if (message_bus_set_topic_qos(bus, topic, &q) != 0) failures++;
        if (message_bus_publish(bus, topic, "t", &v, sizeof(v)) != 0)
            failures++;
    }
    ASSERT_EQ(failures, 0, "first 128 explicit topics publish ok");
    /* 第 129 个新 topic：四条发布路径全拒绝、零投递 */
    ASSERT_EQ(message_bus_publish(bus, "t/full129", "t", &v, sizeof(v)),
              ERR_OVERFLOW, "129th topic publish rejected");
    static char loaned_buf[64];
    ASSERT_EQ(message_bus_publish_loaned(bus, "t/full129", "t",
                                         loaned_buf, sizeof(loaned_buf),
                                         counting_release, NULL),
              ERR_OVERFLOW, "129th topic loaned rejected");
    ASSERT_EQ(g_loaned_release_calls, 0,
              "loaned ownership stays with caller on reject");
    ASSERT_EQ(message_bus_publish_zero_copy(bus, "t/full129", "t",
                                            &v, sizeof(v)),
              ERR_OVERFLOW, "129th topic zero_copy rejected");
    ASSERT_EQ(g_zc_calls, 0, "zc callbacks not fired on table-full reject");
    ShmPayloadRef ref; void* ptr = NULL;
    ASSERT_EQ(message_bus_loan_begin(bus, 8192, &ref, &ptr), 0, "loan");
    memset(ptr, 'G', 8192);
    ASSERT_EQ(message_bus_loan_commit(bus, "t/full129", "t", NULL,
                                      &ref, ptr, 8192),
              ERR_OVERFLOW, "129th topic loan_commit rejected");
    /* 拒绝后改投已有 topic 仍可成功（loan 未被终态销账） */
    ASSERT_EQ(message_bus_loan_commit(bus, "t/full000", "t", NULL,
                                      &ref, ptr, 8192),
              0, "loan retry to existing topic ok");
    usleep(50000);
    pthread_mutex_lock(&c.m);
    int count = c.count;
    pthread_mutex_unlock(&c.m);
    ASSERT_EQ(count, 0, "rejected topic delivered nothing");
    /* 已有 topic 不受影响（拒绝后系统仍可用） */
    ASSERT_EQ(message_bus_publish(bus, "t/full000", "t", &v, sizeof(v)),
              0, "existing topic still publishes");
    message_bus_destroy(bus);
    PASS();
}


/* R7 负例：topic 条目回收——128 是同时在册上限而非生命周期累计。
 * 空闲非显式条目 LRU 回收、显式 QoS 不回收、忙条目（pending>0）
 * 不回收且无候选时如实 ERR_OVERFLOW、回收后统计清零。 */
static void test_bus_topic_recycle_idle(void) {
    TEST("bus topic entry recycle: idle LRU, explicit/busy protected");
    MessageBus* bus = message_bus_create("test_topic_recycle");
    int v = 1, failures = 0;
    char topic[64];
    for (int i = 0; i < 128; i++) {
        snprintf(topic, sizeof topic, "t/rec%03d", i);
        if (message_bus_publish(bus, topic, "t", &v, sizeof(v)) != 0)
            failures++;
    }
    ASSERT_EQ(failures, 0, "first 128 topics publish ok");
    for (int i = 0; i < 200 && message_bus_topic_pending(bus, "t/rec000") != 0; i++)
        usleep(1000);
    usleep(20000);  /* 全部排空，条目空闲可回收 */
    /* 第 129 个：回收最久未发布的 t/rec000 后成功，不再累计拒绝 */
    ASSERT_EQ(message_bus_publish(bus, "t/rec128", "t", &v, sizeof(v)), 0,
              "129th topic recycles idle entry");
    TopicStats st;
    ASSERT_EQ(message_bus_get_topic_stats(bus, "t/rec000", &st),
              ERR_NOT_FOUND, "evicted topic stats gone");
    ASSERT_EQ(message_bus_get_topic_stats(bus, "t/rec128", &st), 0,
              "new topic stats present");
    ASSERT_EQ((int)st.publish_count, 1, "new topic publish_count=1");
    /* 被回收 topic 重新发布：再回收下一个 LRU，统计从零计 */
    ASSERT_EQ(message_bus_publish(bus, "t/rec000", "t", &v, sizeof(v)), 0,
              "evicted topic republishes");
    ASSERT_EQ(message_bus_get_topic_stats(bus, "t/rec000", &st), 0,
              "recreated topic stats present");
    ASSERT_EQ((int)st.publish_count, 1, "recreated stats reset");
    ASSERT_EQ(message_bus_get_topic_stats(bus, "t/rec001", &st),
              ERR_NOT_FOUND, "next LRU evicted");
    /* 显式 QoS 条目不回收：churn 200 个新 topic 后仍在册且配置不变 */
    TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = 7,
                   .policy = QOS_DROP_LATEST, .deadline_ms = 0,
                   .lifespan_ms = 0, .transport = TRANSPORT_INTRA };
    ASSERT_EQ(message_bus_set_topic_qos(bus, "t/rec002", &q), 0, "set qos");
    failures = 0;
    for (int i = 0; i < 200; i++) {
        snprintf(topic, sizeof topic, "t/churn%03d", i);
        if (message_bus_publish(bus, topic, "t", &v, sizeof(v)) != 0)
            failures++;
        if (i % 32 == 31) usleep(5000);  /* 给分发排空留窗口 */
    }
    ASSERT_EQ(failures, 0, "200 churn topics all publish via recycle");
    const TopicQos* got = message_bus_get_topic_qos(bus, "t/rec002");
    ASSERT(got != NULL, "explicit qos topic survives churn");
    ASSERT_EQ((int)got->depth, 7, "explicit qos depth preserved");
    char topics[128][64];
    ASSERT_EQ(message_bus_list_topics(bus, topics, 128), 128,
              "table stays at 128 entries");
    message_bus_destroy(bus);

    /* 忙条目不回收：127 显式 + 1 阻塞分发中（pending=1），无候选
     * 拒绝；排空后同一新 topic 回收该条目成功（拒绝后仍可用）。 */
    bus = message_bus_create("test_topic_recycle_busy");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/busy", block_cb, &c);
    failures = 0;
    for (int i = 0; i < 127; i++) {
        snprintf(topic, sizeof topic, "t/exp%03d", i);
        if (message_bus_set_topic_qos(bus, topic, &q) != 0) failures++;
    }
    ASSERT_EQ(failures, 0, "127 explicit topics");
    ASSERT_EQ(message_bus_publish(bus, "t/busy", "t", &v, sizeof(v)), 0,
              "busy topic publish");
    block_wait_entered(&c, 1);  /* 回调阻塞中，pending=1 */
    ASSERT_EQ(message_bus_publish(bus, "t/newone", "t", &v, sizeof(v)),
              ERR_OVERFLOW, "no evictable entry while busy");
    block_release(&c);
    for (int i = 0; i < 200 && message_bus_topic_pending(bus, "t/busy") != 0; i++)
        usleep(1000);
    ASSERT_EQ(message_bus_publish(bus, "t/newone", "t", &v, sizeof(v)), 0,
              "after drain recycle succeeds");
    ASSERT_EQ(message_bus_get_topic_stats(bus, "t/busy", &st),
              ERR_NOT_FOUND, "drained busy topic evicted");
    message_bus_destroy(bus);
    PASS();
}


/* R8 负例：zero_copy pin 跨回调持有——zc 回调内把全表填成显式 QoS
 * 条目也挤不掉在途 topic，copy 路径照常入队投递（旧实现预检后
 * unpin，回调可回收本条目并占满，copy 失败但 zc 已投递）。回调内
 * 第 128 个显式预建应显式 ERR_OVERFLOW（最后一槽被 pin 占住）。 */
typedef struct { MessageBus* bus; int ok; int overflow; int other; } ZcFillCtx;
static void zc_fill_explicit_cb(const char* topic, const char* sender,
                                uint32_t msg_id, uint64_t ts,
                                const void* data, uint32_t size, void* ud) {
    (void)topic; (void)sender; (void)msg_id; (void)ts; (void)data; (void)size;
    ZcFillCtx* x = (ZcFillCtx*)ud;
    TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = 0,
                   .policy = QOS_DROP_OLDEST, .deadline_ms = 0,
                   .lifespan_ms = 0, .transport = TRANSPORT_INTRA };
    char name[64];
    for (int i = 0; i < 128; i++) {
        snprintf(name, sizeof name, "t/zcexp%03d", i);
        int rc = message_bus_set_topic_qos(x->bus, name, &q);
        if (rc == 0) x->ok++;
        else if (rc == ERR_OVERFLOW) x->overflow++;
        else x->other++;
    }
}
static void test_bus_zero_copy_pin_across_callback(void) {
    TEST("bus zero_copy pin held across callback vs explicit fill");
    MessageBus* bus = message_bus_create("test_zc_pin");
    BlockCtx c = BLOCK_CTX_INIT;
    ZcFillCtx x = { bus, 0, 0, 0 };
    message_bus_subscribe(bus, "t/zcpin", capture_cb, &c);
    message_bus_subscribe_zero_copy(bus, "t/zcpin", zc_fill_explicit_cb, &x);
    int v = 1, failures = 0;
    char topic[64];
    if (message_bus_publish(bus, "t/zcpin", "t", &v, sizeof(v)) != 0)
        failures++;
    for (int i = 0; i < 127; i++) {
        snprintf(topic, sizeof topic, "t/zcother%03d", i);
        if (message_bus_publish(bus, topic, "t", &v, sizeof(v)) != 0)
            failures++;
    }
    ASSERT_EQ(failures, 0, "128 topics publish ok");
    for (int i = 0; i < 200 && message_bus_topic_pending(bus, "t/zcpin") != 0; i++)
        usleep(1000);
    usleep(20000);  /* 全部排空：条目空闲、无 pin 时可被回调回收 */
    pthread_mutex_lock(&c.m); int before = c.count; pthread_mutex_unlock(&c.m);
    ASSERT_EQ(before, 1, "plain got initial publish");
    ASSERT_EQ(message_bus_publish_zero_copy(bus, "t/zcpin", "t", &v, sizeof(v)),
              1, "zero_copy returns notified count, copy enqueued");
    ASSERT_EQ(x.ok, 127, "callback explicit fill: 127 evict idle entries");
    ASSERT_EQ(x.overflow, 1, "128th explicit fill rejected, pinned slot held");
    ASSERT_EQ(x.other, 0, "no other errors in callback fill");
    block_wait_entered(&c, 2);  /* copy 路径投递到 plain 订阅者 */
    TopicStats st;
    ASSERT_EQ(message_bus_get_topic_stats(bus, "t/zcpin", &st), 0,
              "pinned topic entry survives callback fill");
    ASSERT_EQ((int)st.publish_count, 2, "publish_count initial+copy");
    message_bus_destroy(bus);
    PASS();
}


typedef struct { MessageBus* bus; volatile int stop; } QosFlipCtx;
static void* qos_flip_thread(void* arg) {
    QosFlipCtx* x = (QosFlipCtx*)arg;
    for (int i = 0; !x->stop && i < 20000; i++) {
        TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = 0,
                       .policy = QOS_DROP_OLDEST,
                       .deadline_ms = (i & 1) ? 60000u : 0u,
                       .lifespan_ms = (i & 1) ? 0u : 60000u,
                       .transport = TRANSPORT_INTRA };
        message_bus_set_topic_qos(x->bus, "t/qosflip", &q);
    }
    return NULL;
}

static void test_bus_qos_timing_concurrent_flip(void) {
    TEST("bus set_topic_qos lifespan/deadline flip vs dispatch");
    MessageBus* bus = message_bus_create("test_qos_flip");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/qosflip", capture_cb, &c);
    TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = 0,
                   .policy = QOS_DROP_OLDEST, .deadline_ms = 60000,
                   .lifespan_ms = 60000, .transport = TRANSPORT_INTRA };
    ASSERT_EQ(message_bus_set_topic_qos(bus, "t/qosflip", &q), 0, "qos");
    QosFlipCtx x = { bus, 0 };
    pthread_t th;
    pthread_create(&th, NULL, qos_flip_thread, &x);
    int v = 1, failures = 0;
    for (int i = 0; i < 200; i++)
        if (message_bus_publish(bus, "t/qosflip", "t", &v, sizeof(v)) != 0)
            failures++;
    x.stop = 1;
    pthread_join(th, NULL);
    ASSERT_EQ(failures, 0, "publishes during qos flip");
    block_wait_entered(&c, 1);
    message_bus_destroy(bus);
    PASS();
}


/* R5 负例：loan 哈希索引满仓定位 + cb 帧栈 OOM 注入记账 */

static void test_bus_loan_hash_full_registry(void) {
    TEST("bus loan hash index at 4096 outstanding");
    MessageBus* bus = message_bus_create("test_loan_hash");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/loanhash", capture_cb, &c);
    static ShmPayloadRef refs[4096];
    static void* ptrs[4096];
    int failures = 0;
    for (int i = 0; i < 4096; i++)
        if (message_bus_loan_begin(bus, 1024, &refs[i], &ptrs[i]) != 0)
            failures++;
    ASSERT_EQ(failures, 0, "4096 outstanding begins");
    ShmPayloadRef extra; void* ep = NULL;
    ASSERT_EQ(message_bus_loan_begin(bus, 1024, &extra, &ep),
              ERR_OVERFLOW, "4097th outstanding rejected");
    /* 伪造 ref 哈希定位不到、不误杀真 loan */
    ShmPayloadRef forged = refs[2048];
    forged.size += 1024;
    ASSERT_EQ(message_bus_loan_abort(bus, &forged), ERR_NOT_FOUND,
              "forged abort not found");
    memset(ptrs[2048], 'H', 1024);
    ASSERT_EQ(message_bus_loan_commit(bus, "t/loanhash", "t", NULL,
                                      &refs[2048], ptrs[2048], 1024),
              0, "middle loan commit via hash");
    block_wait_entered(&c, 1);
    /* 逆序 abort 全部：旧线性扫描满仓 O(n^2) 持锁，哈希应远快于
     * 2s 上界（高负载下仍宽裕）。 */
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    failures = 0;
    for (int i = 4095; i >= 0; i--) {
        if (i == 2048) continue;
        if (message_bus_loan_abort(bus, &refs[i]) != 0) failures++;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed = (double)(t1.tv_sec - t0.tv_sec) +
                     (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    ASSERT_EQ(failures, 0, "abort all outstanding");
    ASSERT(elapsed < 2.0, "full-registry abort took %.3fs", elapsed);
    ASSERT_EQ(message_bus_loan_begin(bus, 1024, &extra, &ep), 0,
              "begin after mass abort");
    ASSERT_EQ(message_bus_loan_abort(bus, &extra), 0, "cleanup abort");
    message_bus_destroy(bus);
    PASS();
}

static int g_svc_calls;
static void counting_svc_handler(const Message* req, Message* reply,
                                 void* ud) {
    (void)ud; g_svc_calls++;
    reply->data_size = req->data_size;
    if (req->data_size > 0) memcpy(reply->data, req->data, req->data_size);
}

static void test_bus_cb_oom_injection_accounting(void) {
    TEST("bus cb frame OOM injection plain/zc/svc accounting");
    int v = 7;
    /* plain：注入 1 次，回调跳过、全局+topic 两账都记，之后恢复 */
    setenv("FLOW_MSG_BUS_CB_OOM_INJECT", "1", 1);
    MessageBus* bus = message_bus_create("test_cb_oom_plain");
    unsetenv("FLOW_MSG_BUS_CB_OOM_INJECT");
    BlockCtx c = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/cboom", capture_cb, &c);
    ASSERT_EQ(message_bus_publish(bus, "t/cboom", "t", &v, sizeof(v)),
              0, "publish queued");
    uint64_t dropped = 0;
    for (int i = 0; i < 200 && dropped != 1; i++) {
        usleep(10000);
        message_bus_get_stats(bus, NULL, NULL, &dropped);
    }
    ASSERT(dropped == 1, "plain OOM skip counted globally (%lu)",
           (unsigned long)dropped);
    TopicStats ts;
    ASSERT_EQ(message_bus_get_topic_stats(bus, "t/cboom", &ts), 0,
              "topic stats");
    ASSERT(ts.drop_count == 1, "plain OOM skip counted per-topic (%lu)",
           (unsigned long)ts.drop_count);
    pthread_mutex_lock(&c.m); int cnt = c.count; pthread_mutex_unlock(&c.m);
    ASSERT_EQ(cnt, 0, "plain callback skipped under OOM");
    ASSERT_EQ(message_bus_publish(bus, "t/cboom", "t", &v, sizeof(v)),
              0, "publish after injection exhausted");
    block_wait_entered(&c, 1);
    message_bus_destroy(bus);

    /* zc：注入 1 次，回调跳过、返回值不冒充已通知，之后恢复 */
    setenv("FLOW_MSG_BUS_CB_OOM_INJECT", "1", 1);
    bus = message_bus_create("test_cb_oom_zc");
    unsetenv("FLOW_MSG_BUS_CB_OOM_INJECT");
    message_bus_subscribe_zero_copy(bus, "t/cboomzc", counting_zc_cb, NULL);
    g_zc_calls = 0;
    ASSERT_EQ(message_bus_publish_zero_copy(bus, "t/cboomzc", "t",
                                            &v, sizeof(v)),
              0, "zc OOM skip returns 0 notified");
    ASSERT_EQ(g_zc_calls, 0, "zc callback skipped under OOM");
    message_bus_get_stats(bus, NULL, NULL, &dropped);
    ASSERT(dropped == 1, "zc OOM skip counted (%lu)",
           (unsigned long)dropped);
    ASSERT_EQ(message_bus_publish_zero_copy(bus, "t/cboomzc", "t",
                                            &v, sizeof(v)),
              1, "zc after injection exhausted");
    ASSERT_EQ(g_zc_calls, 1, "zc callback runs after injection");
    message_bus_destroy(bus);

    /* svc：注入 1 次，handler 不执行、请求方得 ERR_INTERNAL 不冒充
     * 空回复，之后恢复 */
    setenv("FLOW_MSG_BUS_CB_OOM_INJECT", "1", 1);
    bus = message_bus_create("test_cb_oom_svc");
    unsetenv("FLOW_MSG_BUS_CB_OOM_INJECT");
    g_svc_calls = 0;
    message_bus_register_service(bus, "svc/cboom",
                                 counting_svc_handler, NULL);
    Message reply;
    memset(&reply, 0, sizeof(reply));
    ASSERT_EQ(message_bus_request(bus, "svc/cboom", "t", &v, sizeof(v),
                                  &reply, 2000),
              ERR_INTERNAL, "svc OOM skip explicit internal error");
    ASSERT_EQ(g_svc_calls, 0, "svc handler skipped under OOM");
    memset(&reply, 0, sizeof(reply));
    ASSERT_EQ(message_bus_request(bus, "svc/cboom", "t", &v, sizeof(v),
                                  &reply, 2000),
              0, "svc after injection exhausted");
    ASSERT_EQ(g_svc_calls, 1, "svc handler runs after injection");
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_cb_oom_inject_env_contract(void) {
    TEST("bus cb OOM inject env strict format + per-bus reload");
    int v = 7;
    /* 非法形态一律禁用：符号/空白/0/超上限/尾随垃圾，回调照常跑 */
    const char* bad[] = {" 2", "+2", "2 ", "0", "-3", "abc", "2x",
                         "1000001", "99999999999999999999", "\t1"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        setenv("FLOW_MSG_BUS_CB_OOM_INJECT", bad[i], 1);
        MessageBus* bus = message_bus_create("test_cb_oom_badenv");
        unsetenv("FLOW_MSG_BUS_CB_OOM_INJECT");
        message_bus_subscribe_zero_copy(bus, "t/cboombad",
                                        counting_zc_cb, NULL);
        g_zc_calls = 0;
        ASSERT_EQ(message_bus_publish_zero_copy(bus, "t/cboombad", "t",
                                                &v, sizeof(v)),
                  1, "invalid inject env '%s' disabled", bad[i]);
        ASSERT_EQ(g_zc_calls, 1, "callback runs, env '%s'", bad[i]);
        message_bus_destroy(bus);
    }
    /* per-bus 重装（头文件登记语义）：同 env 下两个 bus 各跳过首个 */
    setenv("FLOW_MSG_BUS_CB_OOM_INJECT", "1", 1);
    MessageBus* b1 = message_bus_create("test_cb_oom_perbus1");
    MessageBus* b2 = message_bus_create("test_cb_oom_perbus2");
    unsetenv("FLOW_MSG_BUS_CB_OOM_INJECT");
    message_bus_subscribe_zero_copy(b1, "t/cboompb", counting_zc_cb, NULL);
    message_bus_subscribe_zero_copy(b2, "t/cboompb", counting_zc_cb, NULL);
    g_zc_calls = 0;
    ASSERT_EQ(message_bus_publish_zero_copy(b1, "t/cboompb", "t",
                                            &v, sizeof(v)),
              0, "bus1 first callback injected skip");
    ASSERT_EQ(message_bus_publish_zero_copy(b2, "t/cboompb", "t",
                                            &v, sizeof(v)),
              0, "bus2 first callback injected skip (per-bus)");
    ASSERT_EQ(g_zc_calls, 0, "both buses skipped once each");
    ASSERT_EQ(message_bus_publish_zero_copy(b1, "t/cboompb", "t",
                                            &v, sizeof(v)),
              1, "bus1 recovered");
    ASSERT_EQ(message_bus_publish_zero_copy(b2, "t/cboompb", "t",
                                            &v, sizeof(v)),
              1, "bus2 recovered");
    message_bus_destroy(b1);
    message_bus_destroy(b2);
    PASS();
}

typedef struct {
    MessageBus* bus;
    volatile int unsub_done;
    int unsub_rc;
} CrossUnsubCtx;

static void zc_unsub_plain_cb(const char* topic, const char* sender,
                              uint32_t id, uint64_t ts, const void* data,
                              uint32_t size, void* ud) {
    (void)topic; (void)sender; (void)id; (void)ts; (void)data; (void)size;
    CrossUnsubCtx* x = (CrossUnsubCtx*)ud;
    /* 在零拷贝回调里反注册另一条线程上阻塞的 plain 订阅：必须等待，
     * 不得因调用方身处回调栈而豁免。 */
    x->unsub_rc = message_bus_unsubscribe(x->bus, "t/plainblock", block_cb);
    x->unsub_done = 1;
}

typedef struct {
    MessageBus* bus;
    int rc;
    volatile int done;
} CrossPubArg;

static void* cross_zc_publish_thread(void* arg) {
    CrossPubArg* a = (CrossPubArg*)arg;
    int v = 1;
    a->rc = message_bus_publish_zero_copy(a->bus, "t/trigger", "t",
                                          &v, sizeof(v));
    a->done = 1;
    return NULL;
}

static void test_bus_cross_callback_unsubscribe_waits(void) {
    TEST("bus cross-callback unsubscribe waits for plain callback");
    MessageBus* bus = message_bus_create("test_cross_unsub");
    BlockCtx plain = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/plainblock", block_cb, &plain);
    CrossUnsubCtx x = { bus, 0, -99 };
    message_bus_subscribe_zero_copy(bus, "t/trigger", zc_unsub_plain_cb, &x);
    int v = 1;
    message_bus_publish(bus, "t/plainblock", "t", &v, sizeof(v));
    block_wait_entered(&plain, 1);
    CrossPubArg pub = { bus, -99, 0 };
    pthread_t th;
    pthread_create(&th, NULL, cross_zc_publish_thread, &pub);
    usleep(150000);
    ASSERT(!x.unsub_done,
           "unsubscribe from zc callback returned while plain in flight");
    block_release(&plain);
    pthread_join(th, NULL);
    ASSERT(x.unsub_done, "unsubscribe completes after plain returns");
    ASSERT_EQ(x.unsub_rc, 0, "cross unsubscribe rc");
    message_bus_destroy(bus);
    PASS();
}


/* Merge wave2 01b x 02: dispatch snapshots pin every matched entry
 * before invoking any callback.  An earlier callback unsubscribing
 * a later snapshot entry must not wait on its own dispatch pin
 * (self-deadlock), and the later entry must be skipped, never
 * invoked after unsubscribe returned. */
typedef struct {
    MessageBus* bus;
    atomic_int first_calls;
    atomic_int later_calls;
    atomic_int unsub_rc;
} SnapUnsubCtx;

static void snap_later_cb(const Message* msg, void* ud) {
    (void)msg;
    SnapUnsubCtx* x = (SnapUnsubCtx*)ud;
    atomic_fetch_add(&x->later_calls, 1);
}
static void snap_first_cb(const Message* msg, void* ud) {
    (void)msg;
    SnapUnsubCtx* x = (SnapUnsubCtx*)ud;
    atomic_fetch_add(&x->first_calls, 1);
    atomic_store(&x->unsub_rc,
                 message_bus_unsubscribe_ex(x->bus, "t/snapunsub",
                                            snap_later_cb, x));
}

static void test_bus_unsubscribe_pending_snapshot_entry(void) {
    TEST("bus earlier callback unsubscribes pending snapshot entry");
    MessageBus* bus = message_bus_create("test_snap_unsub");
    SnapUnsubCtx x = { bus, 0, 0, -99 };
    /* Order matters: first subscribed is dispatched first. */
    message_bus_subscribe(bus, "t/snapunsub", snap_first_cb, &x);
    message_bus_subscribe(bus, "t/snapunsub", snap_later_cb, &x);
    int v = 1;
    message_bus_publish(bus, "t/snapunsub", "t", &v, sizeof(v));
    for (int i = 0; i < 200 && atomic_load(&x.first_calls) == 0; i++)
        usleep(10000);
    usleep(100000);  /* let dispatch reach (and skip) the later entry */
    ASSERT_EQ(atomic_load(&x.first_calls), 1, "first callback ran once");
    ASSERT_EQ(atomic_load(&x.unsub_rc), 0, "pending-entry unsubscribe rc");
    ASSERT_EQ(atomic_load(&x.later_calls), 0,
              "pending snapshot entry invoked after unsubscribe");
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_slot_generation_isolation(void) {
    TEST("bus old unsubscribe not blocked by new slot generation");
    MessageBus* bus = message_bus_create("test_slot_gen");
    BlockCtx a = BLOCK_CTX_INIT, b = BLOCK_CTX_INIT;
    message_bus_subscribe(bus, "t/gen", block_cb, &a);
    int v = 1;
    message_bus_publish(bus, "t/gen", "t", &v, sizeof(v));
    block_wait_entered(&a, 1);
    UnsubArg unsub = { bus, "t/gen", block_cb, &a, -99, 0 };
    pthread_t th;
    pthread_create(&th, NULL, unsub_thread, &unsub);
    usleep(50000);
    /* A 槽位在途未排空：新订阅不得复用同一槽位共用 in_flight */
    message_bus_subscribe(bus, "t/gen", block_cb, &b);
    message_bus_publish(bus, "t/gen", "t", &v, sizeof(v));
    block_wait_entered(&b, 1);
    block_release(&a);
    for (int i = 0; i < 200 && !unsub.done; i++) usleep(10000);
    ASSERT(unsub.done,
           "old unsubscribe blocked by new generation callback");
    pthread_join(th, NULL);
    ASSERT_EQ(unsub.rc, 0, "old unsubscribe rc");
    block_release(&b);
    message_bus_destroy(bus);
    PASS();
}

#define TLS_CHAIN_N 20
typedef struct {
    MessageBus** buses;
    int idx;
    volatile int* deepest_done;
} TlsChainCtx;

static void tls_chain_cb(const char* topic, const char* sender, uint32_t id,
                         uint64_t ts, const void* data, uint32_t size,
                         void* ud) {
    (void)topic; (void)sender; (void)id; (void)ts; (void)data; (void)size;
    TlsChainCtx* c = (TlsChainCtx*)ud;
    if (c->idx + 1 < TLS_CHAIN_N) {
        int v = 1;
        message_bus_publish_zero_copy(c->buses[c->idx + 1], "t/chain", "t",
                                      &v, sizeof(v));
    } else {
        /* 第 20 层嵌套里 destroy 本 bus：TLS 栈须仍跟踪到它并延期，
         * 固定 16 层栈会在此自死锁等自己排空。 */
        message_bus_destroy(c->buses[c->idx]);
        *c->deepest_done = 1;
    }
}

static void test_bus_tls_deep_nesting_destroy(void) {
    TEST("bus destroy deferred at 20-deep cross-bus nesting");
    MessageBus* buses[TLS_CHAIN_N];
    TlsChainCtx ctxs[TLS_CHAIN_N];
    volatile int deepest_done = 0;
    for (int i = 0; i < TLS_CHAIN_N; i++) {
        buses[i] = message_bus_create("test_tls_chain");
        ASSERT(buses[i] != NULL, "chain bus %d", i);
        ctxs[i] = (TlsChainCtx){ buses, i, &deepest_done };
        message_bus_subscribe_zero_copy(buses[i], "t/chain", tls_chain_cb,
                                        &ctxs[i]);
    }
    int v = 1;
    message_bus_publish_zero_copy(buses[0], "t/chain", "t", &v, sizeof(v));
    ASSERT(deepest_done, "deepest destroy must defer, not deadlock");
    for (int i = TLS_CHAIN_N - 1; i >= 0; i--)
        message_bus_destroy(buses[i]);
    PASS();
}

static void svc_fill_sender(const Message* req, Message* reply, void* ud) {
    (void)req; (void)ud;
    memset(reply->sender, 'x', MSG_BUS_MAX_SENDER_LEN);  /* 无 NUL */
    reply->data_size = 0;
}

static void test_bus_request_remap_and_reply_sender(void) {
    TEST("bus request follows remap, reply sender NUL-terminated");
    MessageBus* bus = message_bus_create("test_req_remap");
    ASSERT_EQ(message_bus_register_service(bus, "svc/b", svc_fill_sender,
                                           NULL),
              0, "register svc/b");
    ASSERT_EQ(message_bus_add_remap(bus, "svc/a", "svc/b"), 0, "add remap");
    Message reply;
    int v = 1;
    ASSERT_EQ(message_bus_request(bus, "svc/a", "t", &v, sizeof(v),
                                  &reply, 2000),
              0, "request via remap must reach svc/b");
    ASSERT(reply.sender[MSG_BUS_MAX_SENDER_LEN - 1] == '\0',
           "reply sender must be NUL-terminated");
    ASSERT_EQ((int)strlen(reply.sender), MSG_BUS_MAX_SENDER_LEN - 1,
              "reply sender length");
    message_bus_destroy(bus);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Task Manager Tests                                         */
/* ══════════════════════════════════════════════════════════ */

static void test_tmgr_create_destroy(void) {
    TEST("task_manager create/destroy");
    TaskManager* mgr = task_manager_create();
    ASSERT(mgr != NULL, "create failed");

    uint32_t total, running, error;
    task_manager_get_stats(mgr, &total, &running, &error);
    ASSERT(total == 0 && running == 0 && error == 0, "empty stats should be zero");

    task_manager_destroy(mgr);
    PASS();
}

static void test_tmgr_register(void) {
    TEST("task_manager register task");
    TaskManager* mgr = task_manager_create();
    TaskBase task;
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, 64, "tmgr_test");
    task_base_init(&task, &g_test_vtable, &cfg);

    ASSERT_EQ(task_manager_register(mgr, &task, "tmgr_test"), 0, "register failed");
    ASSERT(task_manager_get_task(mgr, "tmgr_test") != NULL, "get_task should find it");

    uint32_t total;
    task_manager_get_stats(mgr, &total, NULL, NULL);
    ASSERT(total == 1, "total should be 1, got %u", total);

    task_manager_destroy(mgr);
    PASS();
}

static void test_tmgr_list_tasks(void) {
    TEST("task_manager list_tasks");
    TaskManager* mgr = task_manager_create();
    TaskBase t1, t2;
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, 64, "t1");
    task_base_init(&t1, &g_test_vtable, &cfg);
    snprintf(cfg.name, 64, "t2");
    task_base_init(&t2, &g_test_vtable, &cfg);

    task_manager_register(mgr, &t1, "t1");
    task_manager_register(mgr, &t2, "t2");

    char names[8][64];
    int n = task_manager_list_tasks(mgr, names, 8);
    ASSERT(n == 2, "expected 2 tasks, got %d", n);

    int found1 = 0, found2 = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(names[i], "t1") == 0) found1 = 1;
        if (strcmp(names[i], "t2") == 0) found2 = 1;
    }
    ASSERT(found1 && found2, "should find both tasks");

    task_manager_destroy(mgr);
    PASS();
}

static void test_tmgr_health_check(void) {
    TEST("task_manager health_check all ok");
    TaskManager* mgr = task_manager_create();
    TaskBase task;
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, 64, "healthy");
    task_base_init(&task, &g_test_vtable, &cfg);
    task_manager_register(mgr, &task, "healthy");

    int unhealthy = task_manager_health_check(mgr);
    ASSERT(unhealthy == 0, "expected 0 unhealthy, got %d", unhealthy);

    task_manager_destroy(mgr);
    PASS();
}

static void test_tmgr_dependency(void) {
    TEST("task_manager add_dependency");
    TaskManager* mgr = task_manager_create();
    TaskBase t1, t2;
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, 64, "t1");
    task_base_init(&t1, &g_test_vtable, &cfg);
    snprintf(cfg.name, 64, "t2");
    task_base_init(&t2, &g_test_vtable, &cfg);

    task_manager_register(mgr, &t1, "t1");
    task_manager_register(mgr, &t2, "t2");
    ASSERT_EQ(task_manager_add_dependency(mgr, "t2", "t1"), 0, "add_dependency failed");

    task_manager_destroy(mgr);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* IPC Channel Tests                                          */
/* ══════════════════════════════════════════════════════════ */

static void test_ipc_open_close(void) {
    TEST("ipc_channel open/close pub");
    IpcChannel* ch = ipc_channel_open("test_ipc_open", IPC_ROLE_PUBLISHER, 8);
    ASSERT(ch != NULL, "ipc pub open failed");
    ipc_channel_close(ch);
    PASS();

    TEST("ipc_channel open/close sub");
    IpcChannel* pub = ipc_channel_open("test_ipc_open2", IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "pub open failed");
    IpcChannel* sub = ipc_channel_open("test_ipc_open2", IPC_ROLE_SUBSCRIBER, 8);
    ASSERT(sub != NULL, "sub open failed (pub must exist first)");
    ipc_channel_close(sub);
    ipc_channel_close(pub);
    PASS();
}

static void test_ipc_pub_sub(void) {
    TEST("ipc pub/sub message delivery");
    IpcChannel* pub = ipc_channel_open("test_ipc_ps", IPC_ROLE_PUBLISHER, 8);
    ASSERT(pub != NULL, "pub open failed");
    IpcChannel* sub = NULL;
    for (int i = 0; i < 20 && !sub; i++) {
        sub = ipc_channel_open("test_ipc_ps", IPC_ROLE_SUBSCRIBER, 8);
        if (!sub) usleep(50000);
    }
    ASSERT(sub != NULL, "sub open failed");

    BusCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0 };
    ipc_channel_subscribe(sub, bus_counter_cb, &c);
    ipc_channel_start(sub);

    int v = 88;
    int pub_rc = -1;
    for (int i = 0; i < 5; i++) {
        pub_rc = ipc_channel_publish(pub, "t/ipc", "pub", &v, sizeof(v));
        if (pub_rc == 0) break;
        usleep(50000);
    }
    ASSERT_EQ(pub_rc, 0, "publish failed");
    usleep(100000);

    ipc_channel_stop(sub);
    ASSERT(c.count == 1, "expected 1 ipc message, got %d", c.count);
    ASSERT(c.max_val == 88, "expected payload 88, got %d", c.max_val);

    ipc_channel_close(sub);
    ipc_channel_close(pub);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Discovery Tests                                            */
/* ══════════════════════════════════════════════════════════ */

static void test_disc_create_destroy(void) {
    TEST("discovery create/destroy");
    DiscoveryManager* dm = discovery_create("test_node", 0);
    ASSERT(dm != NULL, "discovery create failed");
    if (dm) discovery_destroy(dm);
    PASS();
}

static void test_disc_advertise_topic(void) {
    TEST("discovery advertise topic");
    DiscoveryManager* dm = discovery_create("test_advert", 0);
    ASSERT(dm != NULL, "create failed");

    ASSERT_EQ(discovery_advertise(dm, "sensor/lidar", 0x1234, 0, 10.0), 0, "advertise failed");

    discovery_destroy(dm);
    PASS();
}

static void test_disc_topology(void) {
    TEST("discovery topology is non-NULL");
    DiscoveryManager* dm = discovery_create("test_topo", 0);
    ASSERT(dm != NULL, "create failed");

    const TopologyGraph* topo = discovery_get_topology(dm);
    ASSERT(topo != NULL, "topology should be non-NULL");

    discovery_destroy(dm);
    PASS();
}

static void test_disc_multicast_port_wire(void) {
    TEST("discovery multicast carries business TCP port");
    DiscoveryManager* left = discovery_create("wire_left", CAP_PUBLISHER);
    DiscoveryManager* right = discovery_create("wire_right", CAP_SUBSCRIBER);
    if (!left || !right) {
        if (left) discovery_destroy(left);
        if (right) discovery_destroy(right);
        FAIL("discovery create failed");
        return;
    }

    int setup_ok =
        discovery_set_unicast_port(left, 17701) == 0 &&
        discovery_set_unicast_port(right, 17702) == 0 &&
        discovery_advertise(left, "wire/topic", 0xCAFE, CAP_PUBLISHER, 20.0) == 0 &&
        discovery_advertise(right, "wire/topic", 0xCAFE, CAP_SUBSCRIBER, 20.0) == 0;
    if (!setup_ok) {
        discovery_destroy(left);
        discovery_destroy(right);
        FAIL("discovery wire setup failed");
        return;
    }

    int started_left = discovery_start(left) == 0;
    int started_right = started_left && discovery_start(right) == 0;
    if (!started_right) {
        if (started_left) discovery_stop(left);
        discovery_destroy(left);
        discovery_destroy(right);
        FAIL("discovery start failed");
        return;
    }
    bool left_received_right = false;
    bool right_received_left = false;

    for (int retry = 0; retry < 50; retry++) {
        usleep(50000);
        TopologyGraph left_graph;
        TopologyGraph right_graph;
        int left_rc = discovery_copy_topology(left, &left_graph);
        int right_rc = discovery_copy_topology(right, &right_graph);
        if (left_rc == 0) {
            for (uint32_t i = 0; i < left_graph.node_count; i++) {
                if (strcmp(left_graph.nodes[i].name, "wire_right") == 0 &&
                    left_graph.nodes[i].unicast_port == 17702) {
                    left_received_right = true;
                    break;
                }
            }
        }
        if (right_rc == 0) {
            for (uint32_t i = 0; i < right_graph.node_count; i++) {
                if (strcmp(right_graph.nodes[i].name, "wire_left") == 0 &&
                    right_graph.nodes[i].unicast_port == 17701) {
                    right_received_left = true;
                    break;
                }
            }
        }
        if (left_received_right && right_received_left) break;
    }

    discovery_stop(left);
    discovery_stop(right);
    discovery_destroy(left);
    discovery_destroy(right);

    ASSERT(left_received_right && right_received_left,
           "multicast beacon did not preserve advertised business ports");
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Bag Tests                                                  */
/* ══════════════════════════════════════════════════════════ */

static void test_bag_write_read(void) {
    TEST("bag write and read");
    const char* path = "/tmp/test_bag_write_read.bag";
    BagWriter* w = bag_writer_open(path);
    ASSERT(w != NULL, "bag_writer_open failed");

    Message msg;
    memset(&msg, 0, sizeof(msg));
    snprintf(msg.topic, 64, "t/bag_test");
    msg.data_size = 4;
    int val = 123;
    memcpy(msg.data, &val, sizeof(val));
    msg.timestamp_us = 1000000;
    ASSERT_EQ(bag_writer_write(w, &msg), 0, "bag_writer_write failed");

    val = 456;
    msg.timestamp_us = 2000000;
    memcpy(msg.data, &val, sizeof(val));
    ASSERT_EQ(bag_writer_write(w, &msg), 0, "bag_writer_write 2 failed");
    bag_writer_close(w);

    BagReader* r = bag_reader_open(path);
    ASSERT(r != NULL, "bag_reader_open failed");

    uint64_t msg_count = 0, duration_us = 0;
    ASSERT_EQ(bag_reader_info(r, &msg_count, &duration_us), 0, "bag_reader_info failed");
    ASSERT(msg_count == 2, "expected 2 messages, got %llu", (unsigned long long)msg_count);

    char topics[8][64];
    int n = bag_reader_get_topics(r, topics, 8, NULL);
    ASSERT(n >= 1, "expected >= 1 topic, got %d", n);

    bag_reader_close(r);
    remove(path);
    PASS();
}

static void test_bag_filtered_play(void) {
    TEST("bag filtered playback");
    const char* path = "/tmp/test_bag_filter.bag";
    BagWriter* w = bag_writer_open(path);
    ASSERT(w != NULL, "open failed");

    Message msg;
    memset(&msg, 0, sizeof(msg));
    snprintf(msg.topic, 64, "t/keep");
    msg.data_size = 4;
    msg.timestamp_us = 1000000;
    bag_writer_write(w, &msg);
    snprintf(msg.topic, 64, "t/skip");
    msg.timestamp_us = 2000000;
    bag_writer_write(w, &msg);
    bag_writer_close(w);

    BagReader* r = bag_reader_open(path);
    ASSERT(r != NULL, "reader open failed");

    int played = bag_reader_play_filtered(r, NULL, 0.0f, "t/keep", 0, 0);
    ASSERT(played == 1, "filtered play expected 1, got %d", played);

    bag_reader_close(r);
    remove(path);
    PASS();
}

static void test_bag_async_flush(void) {
    TEST("bag async ring buffer flush");
    const char* path = "/tmp/test_bag_async.bag";
    BagWriter* w = bag_writer_open(path);
    ASSERT(w != NULL, "bag_writer_open failed");

    /* Write 100 messages rapidly — ring buffer + flush thread must keep up */
    Message msg;
    memset(&msg, 0, sizeof(msg));
    snprintf(msg.topic, 64, "t/async");
    msg.data_size = 32;
    memset(msg.data, 0xAB, 32);
    for (int i = 0; i < 100; i++) {
        msg.timestamp_us = (uint64_t)(i * 10000);
        ASSERT_EQ(bag_writer_write(w, &msg), 0, "write %d failed", i);
    }
    bag_writer_close(w);

    /* Verify all 100 messages reached disk */
    BagReader* r = bag_reader_open(path);
    ASSERT(r != NULL, "reader open failed");
    uint64_t count = 0;
    ASSERT_EQ(bag_reader_info(r, &count, NULL), 0, "info failed");
    ASSERT(count == 100, "expected 100 msgs, got %llu", (unsigned long long)count);
    bag_reader_close(r);
    remove(path);
    PASS();
}

static void test_bag_attach_detach(void) {
    TEST("bag attach and auto-record from bus");
    const char* path = "/tmp/test_bag_attach.bag";
    MessageBus* bus = message_bus_create("bag_attach_test");
    ASSERT(bus != NULL, "bus create failed");

    BagWriter* w = bag_writer_open(path);
    ASSERT(w != NULL, "open failed");
    ASSERT_EQ(bag_writer_attach(w, bus), 0, "attach failed");

    /* Publish to bus — bag records via wildcard subscription */
    int val = 42;
    for (int i = 0; i < 10; i++) {
        message_bus_publish(bus, "t/auto", "tester", &val, sizeof(val));
    }
    usleep(100000);  /* let flush thread drain */

    bag_writer_close(w);
    message_bus_destroy(bus);

    BagReader* r = bag_reader_open(path);
    ASSERT(r != NULL, "reader open failed");
    uint64_t count = 0;
    ASSERT_EQ(bag_reader_info(r, &count, NULL), 0, "info failed");
    ASSERT(count == 10, "expected 10 auto-recorded msgs, got %llu",
           (unsigned long long)count);
    bag_reader_close(r);
    remove(path);
    PASS();
}

static void test_bag_empty_close(void) {
    TEST("bag close without any writes");
    const char* path = "/tmp/test_bag_empty.bag";
    BagWriter* w = bag_writer_open(path);
    ASSERT(w != NULL, "open failed");
    bag_writer_close(w);  /* must not crash */

    BagReader* r = bag_reader_open(path);
    ASSERT(r != NULL, "reader open empty bag");
    uint64_t count = 0;
    ASSERT_EQ(bag_reader_info(r, &count, NULL), 0, "info failed");
    ASSERT(count == 0, "expected 0 msgs, got %llu", (unsigned long long)count);
    bag_reader_close(r);
    remove(path);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* FlowRegistry Tests                                         */
/* ══════════════════════════════════════════════════════════ */

static void test_freg_register_task(void) {
    TEST("flow_registry register/get task");
    const char* inputs[] = {"vehicle/state", "sensor/lidar", NULL};
    const char* outputs[] = {"perception/obstacles", NULL};
    flow_registry_register_task("perception", "Sensor fusion task", "libperception.so",
        inputs, outputs, NULL);

    const TaskMeta* t = flow_registry_get_task("perception");
    ASSERT(t != NULL, "task should be found");
    ASSERT(strcmp(t->name, "perception") == 0, "name mismatch");
    ASSERT(t->input_count == 2, "expected 2 inputs, got %d", t->input_count);
    ASSERT(t->output_count == 1, "expected 1 output, got %d", t->output_count);

    PASS();
}

static void test_freg_list_tasks(void) {
    TEST("flow_registry list_tasks");
    TaskMeta buf[8];
    int n = flow_registry_list_tasks(buf, 8);
    ASSERT(n >= 1, "expected >= 1 task, got %d", n);
    PASS();
}

static void test_freg_topic(void) {
    TEST("flow_registry register/get topic");
    TopicQos qos;
    memset(&qos, 0, sizeof(qos));
    qos.depth = 16;
    qos.policy = QOS_DROP_LATEST;
    flow_registry_register_topic("sensor/lidar", 0xDEADBEEF, &qos);

    const TopicMeta* t = flow_registry_get_topic("sensor/lidar");
    ASSERT(t != NULL, "topic should be found");
    ASSERT(t->type_id == 0xDEADBEEF, "type_id mismatch");
    ASSERT(t->qos.depth == 16, "qos depth mismatch");

    PASS();
}

static void test_freg_schema(void) {
    TEST("flow_registry register/get schema");
    flow_registry_register_schema("sensor/lidar", 64, "LidarFrame");

    const FlowSchemaEntry* s = flow_registry_get_schema("sensor/lidar");
    ASSERT(s != NULL, "schema should be found");
    ASSERT(s->struct_size == 64, "struct_size mismatch");
    ASSERT(strcmp(s->type_name, "LidarFrame") == 0, "type_name mismatch");

    PASS();
}

static void test_freg_list_schemas(void) {
    TEST("flow_registry list_schemas");
    FlowSchemaEntry buf[16];
    int n = flow_registry_list_schemas(buf, 16);
    ASSERT(n >= 1, "expected >= 1 schema, got %d", n);
    PASS();
}

static void test_freg_plugin(void) {
    TEST("flow_registry register/get plugin");
    const char* tasks[] = {"perception_task", NULL};
    const char* types[] = {"LidarFrame", "ObstacleList", NULL};
    flow_registry_register_plugin("perception", "libperception.so", tasks, types);

    const PluginMeta* p = flow_registry_get_plugin("perception");
    ASSERT(p != NULL, "plugin should be found");
    ASSERT(p->task_count == 1, "expected 1 task, got %d", p->task_count);
    ASSERT(p->type_count == 2, "expected 2 types, got %d", p->type_count);

    PASS();
}

static void test_freg_json_export(void) {
    TEST("flow_registry JSON export");
    char* json = flow_registry_export_json();
    ASSERT(json != NULL, "JSON export should return non-NULL");
    ASSERT(strstr(json, "\"tasks\"") != NULL, "JSON should contain tasks");
    ASSERT(strstr(json, "\"topics\"") != NULL, "JSON should contain topics");
    ASSERT(strstr(json, "\"plugins\"") != NULL, "JSON should contain plugins");
    ASSERT(strstr(json, "\"schemas\"") != NULL, "JSON should contain schemas");
    ASSERT(strstr(json, "\"params\"") != NULL, "JSON should contain params");
    ASSERT(strstr(json, "\"types\"") != NULL, "JSON should contain types");
    ASSERT(strstr(json, "\"summary\"") != NULL, "JSON should contain summary");
    free(json);
    PASS();
}

static void test_freg_list_types(void) {
    TEST("flow_registry list_types");
    TypeRegistryEntry entry;
    memset(&entry, 0, sizeof(entry));
    snprintf(entry.type_name, sizeof(entry.type_name), "TestTypeMeta");
    entry.type_id     = 0xABCD1234;
    entry.struct_size = 48;
    flow_registry_on_type_registered(&entry);

    FlowTypeMeta types[64];
    int n = flow_registry_list_types(types, 64);
    ASSERT(n > 0, "list_types should return > 0, got %d", n);
    int found = 0;
    for (int i = 0; i < n && i < 64; i++) {
        if (types[i].type_id == 0xABCD1234) {
            ASSERT(strcmp(types[i].name, "TestTypeMeta") == 0, "type name mismatch");
            ASSERT(types[i].struct_size == 48, "struct size mismatch");
            found = 1;
        }
    }
    ASSERT(found, "registered type not found in list_types");
    ASSERT(flow_registry_type_count() >= n, "type_count < listed types");
    PASS();
}

static void test_freg_total_count(void) {
    TEST("flow_registry total_count positive");
    int n = flow_registry_total_count();
    ASSERT(n > 0, "total_count should be positive, got %d", n);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Param Registry                                              */
/* ══════════════════════════════════════════════════════════ */

static void test_param_int_range(void) {
    TEST("param_registry int range validation");
    ASSERT_EQ(param_register_int("test.speed", 50, 0, 100, "test int"), 0,
              "register_int failed");
    ASSERT(param_get_int("test.speed") == 50, "default value wrong");
    ASSERT_EQ(param_set_int("test.speed", 80), 0, "in-range set rejected");
    ASSERT(param_get_int("test.speed") == 80, "set value not applied");
    ASSERT_EQ(param_set_int("test.speed", 101), ERR_INVALID_PARAM,
              "over-max set should be rejected");
    ASSERT_EQ(param_set_int("test.speed", -1), ERR_INVALID_PARAM,
              "under-min set should be rejected");
    ASSERT(param_get_int("test.speed") == 80, "rejected set must not change value");
    PASS();
}

static void test_param_float_range(void) {
    TEST("param_registry float range validation");
    ASSERT_EQ(param_register_float("test.gain", 1.5, 0.5, 5.0, "test float"), 0,
              "register_float failed");
    ASSERT_EQ(param_set_float("test.gain", 2.5), 0, "in-range set rejected");
    ASSERT(param_get_float("test.gain") == 2.5, "set value not applied");
    ASSERT_EQ(param_set_float("test.gain", 5.1), ERR_INVALID_PARAM,
              "over-max set should be rejected");
    ASSERT_EQ(param_set_float("test.gain", 0.4), ERR_INVALID_PARAM,
              "under-min set should be rejected");
    PASS();
}

static void test_param_not_found(void) {
    TEST("param_registry unknown name → NOT_FOUND");
    ASSERT_EQ(param_set_int("test.does_not_exist", 1), ERR_NOT_FOUND,
              "set on unknown param should return NOT_FOUND");
    ASSERT_EQ(param_set_int(NULL, 1), ERR_INVALID_PARAM,
              "NULL name should return INVALID_PARAM");
    PASS();
}

static void test_param_registry_bridge(void) {
    TEST("flow_registry_list_params sees param_registry entries");
    enum { PM_BUF_MAX = 64 };
    FlowParamMeta pm[PM_BUF_MAX];
    int n = flow_registry_list_params(pm, PM_BUF_MAX);
    ASSERT(n > 0, "list_params should return > 0, got %d", n);
    int found = 0;
    for (int i = 0; i < n && i < PM_BUF_MAX; i++)
        if (strcmp(pm[i].name, "test.speed") == 0) found = 1;
    ASSERT(found, "test.speed not visible through flow_registry");
    ASSERT(flow_registry_param_count() == n,
           "list_params returns total (R7), count=%d n=%d",
           flow_registry_param_count(), n);
    PASS();
}


/* ══════════════════════════════════════════════════════════ */
/* L3-P2 冗余：雷达帧经真实总线往返（组帧→序列化→反序列化）      */
/* ══════════════════════════════════════════════════════════ */
static RadarFrame g_radar_rx;
static int        g_radar_rx_count;

static void on_radar_frame(const Message* msg, void* ud) {
    (void)ud;
    const RadarFrame* f = (const RadarFrame*)_msg_cast_impl(
        msg, RADARFRAME_TYPE_ID, sizeof(RadarFrame), "RadarFrame");
    if (!f) return;
    g_radar_rx = *f;
    g_radar_rx_count++;
}

static void test_radar_frame_roundtrip(void) {
    TEST("radar: 组帧→总线往返（目标内容保持不变）");
    MessageBus* bus = message_bus_create("test_radar");
    ASSERT(bus != NULL, "bus create");

    g_radar_rx_count = 0;
    memset(&g_radar_rx, 0, sizeof(g_radar_rx));
    message_bus_subscribe(bus, "sensor/radar", on_radar_frame, NULL);

    RadarConfig cfg = { .range_max_m = 200.0, .hfov_deg = 90.0,
                        .range_noise_std_m = 0.0, .azimuth_noise_std_deg = 0.0 };
    RadarEgo ego = { .x = 0.0, .y = 0.0, .heading = 0.0, .speed = 12.0 };
    RadarObsTarget t[2] = {
        { .x = 40.0, .y = 2.0, .length = 4.0, .width = 2.0 },
        { .x = 90.0, .y = -3.0, .length = 4.0, .width = 2.0 },
    };
    RadarFrame frame;
    uint64_t rng = 42;
    const uint32_t n = radar_build_frame(&cfg, &ego, t, 2, 0.0, &rng, &frame);
    frame.frame_id = 7;
    frame.timestamp_us = 123456789ULL;
    frame.sensor_id = 0;
    frame.reserved = 0;
    ASSERT(n == 2, "two targets within range/FOV must be built");

    Message m;
    msg_init_typed(&m, "sensor/radar", "test", RADARFRAME_TYPE_ID,
                   RADARFRAME_SCHEMA_VERSION, &frame, sizeof(frame));
    ASSERT(message_bus_publish(bus, "sensor/radar", "test", m.data, m.data_size) == 0,
          "publish radar frame");

    for (int i = 0; i < 50 && g_radar_rx_count == 0; i++) usleep(2000);
    ASSERT(g_radar_rx_count == 1, "subscriber must receive exactly one frame");
    ASSERT(g_radar_rx.count == 2, "received frame must carry 2 targets");
    ASSERT(g_radar_rx.frame_id == 7, "frame_id must survive the round trip");
    ASSERT(g_radar_rx.timestamp_us == 123456789ULL, "timestamp must survive");
    ASSERT(fabs((double)g_radar_rx.targets[0].range_m - 40.0) < 0.05,
          "first target range must survive the round trip");
    ASSERT(fabs((double)g_radar_rx.targets[0].azimuth_deg -
               (float)(atan2(2.0, 40.0) * 180.0 / M_PI)) < 0.05,
          "first target azimuth must survive the round trip");

    message_bus_destroy(bus);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Main                                                        */
/* ══════════════════════════════════════════════════════════ */


/* ══════════════════════════════════════════════════════════ */
/* ⑤ 参数生效契约（2026-12-18 第一刀）                          */
/* ══════════════════════════════════════════════════════════ */

static double g_cb_seen_value = 0.0;
static int    g_cb_calls = 0;
static void contract_cb(const char* name, ParamValue old_v, ParamValue new_v,
                        void* user_data) {
    (void)old_v; (void)user_data;
    g_cb_calls++;
    /* 回调在锁外：回调里读参数不得自死锁（旧实现持锁调回调） */
    g_cb_seen_value = param_get_float(name);
    ASSERT(g_cb_seen_value == new_v.float_val, "callback sees new value");
}

static void test_param_contract_hot_callback(void) {
    TEST("param contract: hot callback fires outside lock");
    ASSERT_EQ(param_register_float("contract.hot_gain", 1.0, 0.0, 10.0, "hot"), 0,
              "register hot param failed");
    ASSERT(!param_is_hot_reload("contract.hot_gain"),
           "not hot before declaration");
    ASSERT_EQ(param_set_callback("contract.hot_gain", contract_cb, NULL), 0,
              "set_callback failed");
    ASSERT(param_is_hot_reload("contract.hot_gain"),
           "callback declaration must imply hot");
    g_cb_calls = 0;
    ASSERT_EQ(param_set_float("contract.hot_gain", 3.5), 0, "hot set failed");
    ASSERT(g_cb_calls == 1, "callback must fire exactly once, got %d", g_cb_calls);
    ASSERT(g_cb_seen_value == 3.5, "consumer saw %.2f want 3.5", g_cb_seen_value);
    PASS();
}

static void test_param_contract_conflicts(void) {
    TEST("param contract: registration conflicts rejected");
    ASSERT_EQ(param_register_int("contract.conflict", 5, 0, 10, "c"), 0,
              "first register failed");
    ASSERT_EQ(param_set_int("contract.conflict", 7), 0, "set failed");
    /* 同名同类型同元信息：幂等且保留现值 */
    ASSERT_EQ(param_register_int("contract.conflict", 5, 0, 10, "c"), 0,
              "identical re-register must be idempotent");
    ASSERT(param_get_int("contract.conflict") == 7,
           "idempotent re-register must keep current value");
    /* 改类型 / 改范围 / 改 default：报错且不覆盖 */
    ASSERT_EQ(param_register_float("contract.conflict", 5.0, 0.0, 10.0, "c"),
              ERR_TYPE_MISMATCH, "type change must be rejected");
    ASSERT(param_register_int("contract.conflict", 5, 0, 20, "c") != 0,
           "range change must be rejected");
    ASSERT(param_register_int("contract.conflict", 6, 0, 10, "c") != 0,
           "default change must be rejected");
    ASSERT(param_get_int("contract.conflict") == 7,
           "rejected re-register must not change value");
    /* 非法注册：min>max、NaN、超长名 */
    ASSERT(param_register_int("contract.bad_range", 5, 10, 0, "c") != 0,
           "min>max must be rejected");
    ASSERT(param_register_float("contract.nan", NAN, 0.0, 1.0, "c") != 0,
           "NaN default must be rejected");
    char long_name[80];
    memset(long_name, 'a', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';
    ASSERT(param_register_int(long_name, 1, 0, 2, "c") != 0,
           "overlong name must be rejected, not truncated");
    /* default 越界：钳制注册 + 返回错误（get 不读 0） */
    ASSERT(param_register_float("contract.clamped", 99.0, 0.0, 10.0, "c") != 0,
           "out-of-range default must return error");
    ASSERT(param_get_float("contract.clamped") == 10.0,
           "out-of-range default must be clamped, got %.2f",
           param_get_float("contract.clamped"));
    PASS();
}

static void test_param_contract_try_get_and_set(void) {
    TEST("param contract: try_get distinguishes missing/type");
    int64_t iv = -1;
    double fv = -1.0;
    ASSERT_EQ(param_try_get_int("contract.no_such", &iv), ERR_NOT_FOUND,
              "missing param must be NOT_FOUND");
    ASSERT_EQ(param_try_get_float("contract.conflict", &fv), ERR_TYPE_MISMATCH,
              "wrong type must be TYPE_MISMATCH");
    ASSERT_EQ(param_try_get_int("contract.conflict", &iv), ERR_OK,
              "try_get existing failed");
    ASSERT(iv == 7, "try_get value wrong: %lld", (long long)iv);
    /* SET 区分缺失/类型不符；NaN/Inf/超长字符串拒绝 */
    ASSERT_EQ(param_set_float("contract.conflict", 1.0), ERR_TYPE_MISMATCH,
              "set wrong type must be TYPE_MISMATCH");
    ASSERT_EQ(param_register_float("contract.finite", 1.0, 0.0, 10.0, "c"), 0,
              "register finite failed");
    ASSERT(param_set_float("contract.finite", NAN) != 0, "NaN set must fail");
    ASSERT(param_set_float("contract.finite", INFINITY) != 0, "Inf set must fail");
    ASSERT(param_get_float("contract.finite") == 1.0,
           "rejected NaN/Inf set must not change value");
    ASSERT_EQ(param_register_string("contract.label", "ok", "c"), 0,
              "register string failed");
    char long_str[80];
    memset(long_str, 'b', sizeof(long_str) - 1);
    long_str[sizeof(long_str) - 1] = '\0';
    ASSERT(param_set_string("contract.label", long_str) != 0,
           "overlong string set must fail, not truncate");
    char buf[64] = {0};
    ASSERT_EQ(param_try_get_string("contract.label", buf, sizeof(buf)), ERR_OK,
              "try_get_string failed");
    ASSERT(strcmp(buf, "ok") == 0, "string value changed by rejected set");
    PASS();
}

static void test_param_bridge_contract(void) {
    TEST("param bridge: SET applied=hot vs restart-required");
    char sock[108];
    snprintf(sock, sizeof(sock), "/tmp/flow_param_test_%ld.sock", (long)getpid());
    unlink(sock);
    setenv(PARAM_BRIDGE_SOCK_ENV, sock, 1);

    ASSERT_EQ(param_register_float("contract.bridge_hot", 1.0, 0.0, 10.0, "c"), 0,
              "register bridge_hot failed");
    ASSERT_EQ(param_enable_hot_reload("contract.bridge_hot"), 0,
              "enable hot failed");
    ASSERT_EQ(param_register_float("contract.bridge_cold", 1.0, 0.0, 10.0, "c"), 0,
              "register bridge_cold failed");

    ParamBridgeServer* srv = param_bridge_server_start(sock);
    ASSERT(srv != NULL, "bridge server start failed");
    char resp[512];

    ASSERT_EQ(param_bridge_client_request("SET contract.bridge_hot 4.5",
                                          resp, sizeof(resp)), ERR_OK,
              "hot SET failed: %s", resp);
    ASSERT(strstr(resp, "applied=hot") != NULL,
           "hot SET must report applied=hot, got '%s'", resp);
    ASSERT(param_get_float("contract.bridge_hot") == 4.5,
           "polling consumer must see new hot value");

    ASSERT_EQ(param_bridge_client_request("SET contract.bridge_cold 4.5",
                                          resp, sizeof(resp)), ERR_OK,
              "cold SET failed: %s", resp);
    ASSERT(strstr(resp, "applied=restart-required") != NULL,
           "non-hot SET must not claim hot, got '%s'", resp);

    ASSERT(param_bridge_client_request("SET contract.bridge_hot nan",
                                       resp, sizeof(resp)) != ERR_OK,
           "NaN SET over bridge must be rejected");
    ASSERT(param_bridge_client_request("GET contract.no_such",
                                       resp, sizeof(resp)) == ERR_NOT_FOUND,
           "GET unknown must be NOT_FOUND");

    /* 第二个服务端不得劫持活 socket */
    ParamBridgeServer* srv2 = param_bridge_server_start(sock);
    ASSERT(srv2 == NULL, "second server must refuse to hijack live socket");
    ASSERT_EQ(param_bridge_client_request("GET contract.bridge_hot",
                                          resp, sizeof(resp)), ERR_OK,
              "first server must still serve after hijack attempt");

    param_bridge_server_stop(srv);
    unsetenv(PARAM_BRIDGE_SOCK_ENV);

    /* 路径上是普通文件：拒绝 unlink、不删文件 */
    char plain[108];
    snprintf(plain, sizeof(plain), "/tmp/flow_param_plain_%ld", (long)getpid());
    FILE* f = fopen(plain, "w");
    ASSERT(f != NULL, "create plain file failed");
    fputs("keep me", f);
    fclose(f);
    ParamBridgeServer* srv3 = param_bridge_server_start(plain);
    ASSERT(srv3 == NULL, "server must refuse non-socket path");
    f = fopen(plain, "r");
    ASSERT(f != NULL, "plain file must not be deleted");
    if (f) fclose(f);
    unlink(plain);
    PASS();
}


static int write_temp_config(const char* path, const char* json);

/* ── ⑤ R2：hot 生命周期 / 分帧 / 字段名严格化 ── */

static void test_param_r2_hot_lifecycle(void) {
    TEST("param R2: hot accounts lifecycle + callback slot");
    ASSERT_EQ(param_register_float("r2.life", 1.0, 0.0, 10.0, "c"), 0, "reg");
    ASSERT_EQ(param_set_callback("r2.life", contract_cb, NULL), 0, "cb");
    ASSERT(param_is_hot_reload("r2.life"), "callback account => hot");
    /* 单槽：不同回调抢占拒绝，不静默覆盖；同一回调幂等 */
    ASSERT_EQ(param_set_callback("r2.life", contract_cb, (void*)1), ERR_BUSY,
              "different callback must be BUSY");
    ASSERT_EQ(param_set_callback("r2.life", contract_cb, NULL), 0,
              "same callback idempotent");
    /* 注销回调：无轮询账时 hot 落下（原 applied=hot 假报） */
    ASSERT_EQ(param_set_callback("r2.life", NULL, NULL), 0, "unregister cb");
    ASSERT(!param_is_hot_reload("r2.life"),
           "hot must drop after callback unregister");
    /* 轮询账独立：enable/disable */
    ASSERT_EQ(param_enable_hot_reload("r2.life"), 0, "enable polling");
    ASSERT(param_is_hot_reload("r2.life"), "polling account => hot");
    ASSERT_EQ(param_set_callback("r2.life", contract_cb, NULL), 0, "cb again");
    ASSERT_EQ(param_disable_hot_reload("r2.life"), 0, "disable polling");
    ASSERT(param_is_hot_reload("r2.life"),
           "callback account alone keeps hot");
    ASSERT_EQ(param_set_callback("r2.life", NULL, NULL), 0, "unregister2");
    ASSERT(!param_is_hot_reload("r2.life"), "both accounts clear => cold");
    /* 非法 name（空格污染行协议）拒绝 */
    ASSERT(param_register_int("r2.bad name", 1, 0, 2, "c") != 0,
           "name with space must be rejected");
    /* try_get_string 缓冲不足报错不截断 */
    ASSERT_EQ(param_register_string("r2.label", "hello", "c"), 0, "reg str");
    char tiny[3];
    ASSERT_EQ(param_try_get_string("r2.label", tiny, sizeof(tiny)),
              ERR_OVERFLOW, "small buffer must be OVERFLOW");
    /* export_json 转义：引号/反斜杠不得产出非法 JSON */
    ASSERT_EQ(param_set_string("r2.label", "a\"b\\c"), 0, "set quote str");
    char* js = param_export_json();
    ASSERT(js != NULL, "export json null");
    ASSERT(strstr(js, "a\\\"b\\\\c") != NULL,
           "export must escape quote/backslash: %s", js);
    free(js);
    PASS();
}

static void test_param_r2_bridge_framing(void) {
    TEST("param R2: bridge framing split-packet + strict tokens");
    char sock[108];
    snprintf(sock, sizeof(sock), "/tmp/flow_param_r2_%ld.sock", (long)getpid());
    unlink(sock);
    setenv(PARAM_BRIDGE_SOCK_ENV, sock, 1);
    ASSERT_EQ(param_register_int("r2.framed", 1, 0, 1000, "c"), 0, "reg int");
    ASSERT_EQ(param_enable_hot_reload("r2.framed"), 0, "hot");
    ParamBridgeServer* srv = param_bridge_server_start(sock);
    ASSERT(srv != NULL, "server start");

    /* 分包：先发半截、延迟、再发剩余——必须应用完整值 100 不是 1 */
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    ASSERT(fd >= 0, "raw socket");
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock);
    ASSERT(connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0, "connect");
    ASSERT(write(fd, "SET r2.framed 1", 15) == 15, "write part1");
    usleep(300 * 1000);
    ASSERT(write(fd, "00\n", 3) == 3, "write part2");
    char resp[256] = {0};
    ssize_t n = read(fd, resp, sizeof(resp) - 1);
    close(fd);
    ASSERT(n > 0 && strstr(resp, "OK 100 applied=hot") != NULL,
           "split packet must apply 100, got '%s'", resp);
    ASSERT(param_get_int("r2.framed") == 100, "value must be 100");

    char out[512];
    /* GET 多余 token / 超长 name（截断命中前缀）/ 截断请求拒绝 */
    ASSERT(param_bridge_client_request("GET r2.framed extra", out, sizeof(out)) != ERR_OK,
           "GET extra token must fail");
    char longreq[160];
    snprintf(longreq, sizeof(longreq), "GET r2.framed%s",
             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    ASSERT(param_bridge_client_request(longreq, out, sizeof(out)) != ERR_OK,
           "overlong name must fail, not truncate to prefix");
    ASSERT(param_bridge_client_request("SET r2.framed 5 6", out, sizeof(out)) != ERR_OK,
           "SET extra token must fail");
    ASSERT(param_get_int("r2.framed") == 100, "rejected sets must not change value");
    /* 注销轮询后回执降级 */
    ASSERT_EQ(param_disable_hot_reload("r2.framed"), 0, "disable hot");
    ASSERT_EQ(param_bridge_client_request("SET r2.framed 7", out, sizeof(out)),
              ERR_OK, "cold set");
    ASSERT(strstr(out, "applied=restart-required") != NULL,
           "after disable must report restart-required, got '%s'", out);
    param_bridge_server_stop(srv);
    unsetenv(PARAM_BRIDGE_SOCK_ENV);
    PASS();
}

static void test_config_r2_strict(void) {
    TEST("config R2: unknown fields/dup keys/trailing garbage");
    char path[108];
    snprintf(path, sizeof(path), "/tmp/flow_cfg_r2_%ld.json", (long)getpid());
    const char* one = "\"processes\":[{\"name\":\"a\",\"library_path\":\"liba.so\"}]";
    char buf[1024];
    /* 顶层字段名拼写：不得静默默认模式+0 进程 */
    snprintf(buf, sizeof(buf), "{\"schedular\":{\"mode\":\"classic\"},%s}", one);
    write_temp_config(path, buf);
    ASSERT(config_load(path) == NULL, "top unknown field must fail");
    snprintf(buf, sizeof(buf), "{\"proceses\":[{\"name\":\"a\",\"library_path\":\"x\"}]}");
    write_temp_config(path, buf);
    ASSERT(config_load(path) == NULL, "proceses typo must fail");
    /* process 层未知字段 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\",\"auto_strt\":true}]}");
    ASSERT(config_load(path) == NULL, "process unknown field must fail");
    /* 重复键 / 尾随垃圾 / processes 缺失或为空 */
    snprintf(buf, sizeof(buf),
             "{\"profile\":\"hw\",\"profile\":\"bogus\",%s}", one);
    write_temp_config(path, buf);
    ASSERT(config_load(path) == NULL, "duplicate key must fail");
    snprintf(buf, sizeof(buf), "{%s} GARBAGE", one);
    write_temp_config(path, buf);
    ASSERT(config_load(path) == NULL, "trailing garbage must fail");
    write_temp_config(path, "{\"profile\":\"hw\"}");
    ASSERT(config_load(path) == NULL, "missing processes must fail");
    write_temp_config(path, "{\"processes\":[]}");
    ASSERT(config_load(path) == NULL, "empty processes must fail");
    /* subscribe qos 真解析：policy 拼写失败 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"subscribe\":[{\"topic\":\"t\",\"qos\":{\"policy\":\"drop_oldst\"}}]}]}");
    ASSERT(config_load(path) == NULL, "subscribe qos typo must fail");
    /* params 字符串垃圾 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":\"{not json\"}]}");
    ASSERT(config_load(path) == NULL, "params garbage string must fail");
    /* allow_hung_subs + subscribe type/qos save 往返保留 */
    write_temp_config(path,
        "{\"allow_hung_subs\":[\"sensor/pose\"],"
        "\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"subscribe\":[{\"topic\":\"t\",\"type\":\"T\","
        "\"qos\":{\"depth\":3,\"policy\":\"block\"}}]}]}");
    LauncherConfig* cfg = config_load(path);
    ASSERT(cfg != NULL, "valid r2 config must load");
    ASSERT(cfg->allow_hung_subs_count == 1, "allow_hung parsed");
    ASSERT(cfg->processes[0].auto_start, "auto_start defaults true");
    char path2[120];
    snprintf(path2, sizeof(path2), "%s.out", path);
    ASSERT_EQ(config_save(cfg, path2), 0, "save");
    LauncherConfig* cfg2 = config_load(path2);
    ASSERT(cfg2 != NULL, "reload saved");
    ASSERT(cfg2->allow_hung_subs_count == 1 &&
           strcmp(cfg2->allow_hung_subs[0], "sensor/pose") == 0,
           "allow_hung_subs lost in roundtrip");
    ASSERT(strcmp(cfg2->processes[0].subscribe[0].type, "T") == 0 &&
           cfg2->processes[0].subscribe[0].qos_depth == 3,
           "subscribe type/qos lost in roundtrip");
    /* 非法 mode 保存拒绝，不静默写 classic */
    cfg->scheduler.mode = 7;
    ASSERT(config_save(cfg, path2) != 0, "invalid mode save must fail");
    config_free(cfg);
    config_free(cfg2);
    unlink(path);
    unlink(path2);
    PASS();
}

static int write_temp_config(const char* path, const char* json) {
    FILE* f = fopen(path, "w");
    if (!f) return -1;
    fputs(json, f);
    fclose(f);
    return 0;
}


/* ── ⑤ R3：注销在途同步 / ABI 握手 / 引用计数 / params 键 / 并发连接 ── */

static volatile int g_block_cb_entered = 0;
static volatile int g_block_cb_release = 0;
static volatile int g_block_cb_done = 0;
static void blocking_cb(const char* name, ParamValue old_v, ParamValue new_v,
                        void* user_data) {
    (void)name; (void)old_v; (void)new_v; (void)user_data;
    g_block_cb_entered = 1;
    while (!g_block_cb_release) usleep(1000);
    g_block_cb_done = 1;
}
static void* r3_set_thread(void* arg) {
    (void)arg;
    param_set_float("r3.block", 2.0);
    return NULL;
}
static volatile int g_unreg_returned = 0;
static void* r3_unreg_thread(void* arg) {
    (void)arg;
    param_set_callback("r3.block", NULL, NULL);
    g_unreg_returned = 1;
    return NULL;
}

static void test_param_r3_callback_unregister_waits(void) {
    TEST("param R3: callback unregister waits for in-flight");
    ASSERT_EQ(param_register_float("r3.block", 1.0, 0.0, 10.0, "c"), 0, "reg");
    ASSERT_EQ(param_set_callback("r3.block", blocking_cb, NULL), 0, "cb");
    g_block_cb_entered = g_block_cb_release = g_block_cb_done = 0;
    g_unreg_returned = 0;
    pthread_t setter, unreg;
    pthread_create(&setter, NULL, r3_set_thread, NULL);
    for (int i = 0; i < 2000 && !g_block_cb_entered; i++) usleep(1000);
    ASSERT(g_block_cb_entered, "callback must be in-flight");
    pthread_create(&unreg, NULL, r3_unreg_thread, NULL);
    usleep(200 * 1000);
    ASSERT(!g_unreg_returned,
           "unregister must wait for in-flight callback (user_data lifetime)");
    g_block_cb_release = 1;
    pthread_join(setter, NULL);
    pthread_join(unreg, NULL);
    ASSERT(g_block_cb_done && g_unreg_returned, "both must finish after release");
    ASSERT(!param_is_hot_reload("r3.block"), "cold after unregister");
    PASS();
}

/* 旧布局二进制引用的无校验符号：必须显式拒绝，不往旧缓冲溢写。 */
extern int param_list_all_legacy(ParamEntry* buf, int max)
    __asm__("param_list_all");
extern int param_get_entry_copy_legacy(const char* name, ParamEntry* out)
    __asm__("param_get_entry_copy");
extern const ParamEntry* param_get_entry_legacy(const char* name)
    __asm__("param_get_entry");

static void test_param_r3_abi_handshake(void) {
    TEST("param R3: ParamEntry ABI handshake + legacy refuse");
    ASSERT_EQ(param_registry_abi_check(PARAM_REGISTRY_ABI_VERSION,
                                       sizeof(ParamEntry)), ERR_OK,
              "current layout must pass");
    ASSERT_EQ(param_registry_abi_check(1, sizeof(ParamEntry)),
              ERR_SIZE_MISMATCH, "old version must be refused");
    ASSERT_EQ(param_registry_abi_check(PARAM_REGISTRY_ABI_VERSION,
                                       sizeof(ParamEntry) - 8),
              ERR_SIZE_MISMATCH, "old entry size must be refused");
    ParamEntry buf[4];
    ASSERT_EQ(param_list_all_checked(buf, 4, sizeof(ParamEntry) - 8,
                                     PARAM_REGISTRY_ABI_VERSION), 0,
              "checked list with stale size must refuse");
    ASSERT(param_list_all(buf, 4) > 0, "macro list must work");
    ASSERT_EQ(param_list_all_legacy(buf, 4), 0,
              "legacy unchecked list must refuse, not overflow old buffer");
    ParamEntry one;
    ASSERT_EQ(param_get_entry_copy_legacy("r3.block", &one),
              ERR_SIZE_MISMATCH, "legacy unchecked copy must refuse");
    ASSERT(param_get_entry_legacy("r3.block") == NULL,
           "legacy unchecked get_entry must refuse");
    ASSERT(param_get_entry("r3.block") != NULL, "macro get_entry must work");
    PASS();
}

static void test_param_r3_hot_refcount(void) {
    TEST("param R3: polling claim refcount + conflict not hot");
    ASSERT_EQ(param_register_float("r3.ref", 1.0, 0.0, 10.0, "c"), 0, "reg");
    ASSERT_EQ(param_enable_hot_reload("r3.ref"), 0, "claim1");
    ASSERT_EQ(param_enable_hot_reload("r3.ref"), 0, "claim2");
    ASSERT_EQ(param_disable_hot_reload("r3.ref"), 0, "release1");
    ASSERT(param_is_hot_reload("r3.ref"),
           "one claim left must stay hot (multi-consumer)");
    ASSERT_EQ(param_disable_hot_reload("r3.ref"), 0, "release2");
    ASSERT(!param_is_hot_reload("r3.ref"), "claims exhausted => cold");
    ASSERT(param_disable_hot_reload("r3.ref") != 0,
           "disable with no claim must error, not silently succeed");
    /* 注册冲突不得置 hot：冲突方未必真消费 */
    ASSERT_EQ(param_register_float("r3.conflict", 1.0, 0.0, 10.0, "c"), 0,
              "reg conflict base");
    ASSERT(param_register_float_hot("r3.conflict", 1.0, 0.0, 99.0, "c") != 0,
           "conflicting hot register must error");
    ASSERT(!param_is_hot_reload("r3.conflict"),
           "conflict must not mark hot");
    /* 钳制注册（条目已建、值被消费）仍置 hot */
    ASSERT(param_register_float_hot("r3.clamped", 99.0, 0.0, 10.0, "c") != 0,
           "clamped hot register returns error");
    ASSERT(param_is_hot_reload("r3.clamped"), "clamped entry is consumed => hot");
    /* R6：owned 声明匿名 disable 动不了，须出示 token 释放 */
    ASSERT(param_disable_hot_reload("r3.clamped") != 0,
           "anonymous disable must not release owned claim");
    ASSERT(param_is_hot_reload("r3.clamped"), "owned claim survives anon disable");
    uint64_t tok = 0;
    ASSERT_EQ(param_register_float_hot_owned("r3.clamped", 10.0, 0.0, 10.0,
                                             "c", "r3", &tok), 0,
              "re-register owned returns token");
    ASSERT(tok != 0, "token issued");
    ASSERT_EQ(param_disable_hot_reload_owned("r3.clamped", tok), 0,
              "release clamped claim with token");
    PASS();
}

static void test_config_r3_params_keys(void) {
    TEST("config R3: params key typo/dup rejected, new key warns");
    char path[108];
    snprintf(path, sizeof(path), "/tmp/flow_cfg_r3_%ld.json", (long)getpid());
    /* 对象形态 params 拼写：pid_kpp 距 pid_kp 编辑距离 1，须失败 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":{\"pid_kpp\":1.0}}]}");
    ASSERT(config_load(path) == NULL, "params typo pid_kpp must fail");
    /* 字符串形态重复键 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":\"{\\\"pid_kp\\\":1,\\\"pid_kp\\\":999}\"}]}");
    ASSERT(config_load(path) == NULL, "params string duplicate key must fail");
    /* 字符串形态拼写 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":\"{\\\"cruise_sped\\\":2.0}\"}]}");
    ASSERT(config_load(path) == NULL, "params string typo must fail");
    /* 已知键 + 远离已知集的新键（WARN 放行，schema 在节点侧） */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":{\"pid_kp\":1.0,\"brand_new_widget_gain\":3}}]}");
    LauncherConfig* cfg = config_load(path);
    ASSERT(cfg != NULL, "known + far unknown params key must load");
    config_free(cfg);
    /* _commentary 不再冒充注释白名单 */
    write_temp_config(path,
        "{\"_commentary\":\"x\",\"processes\":[{\"name\":\"a\","
        "\"library_path\":\"x\"}]}");
    ASSERT(config_load(path) == NULL, "_commentary must not pass whitelist");
    unlink(path);
    PASS();
}

static void test_param_r3_bridge_concurrent(void) {
    TEST("param R3: slow bridge client does not block others");
    char sock[108];
    snprintf(sock, sizeof(sock), "/tmp/flow_param_r3_%ld.sock", (long)getpid());
    unlink(sock);
    setenv(PARAM_BRIDGE_SOCK_ENV, sock, 1);
    ParamBridgeServer* srv = param_bridge_server_start(sock);
    ASSERT(srv != NULL, "server start");
    /* 慢客户端：连上只发半截，拖住分帧截止 */
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    ASSERT(fd >= 0, "raw socket");
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock);
    ASSERT(connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0, "connect");
    ASSERT(write(fd, "GET r3.ref", 10) == 10, "partial write");
    usleep(100 * 1000);
    /* 另一请求应立即得到服务，不等慢客户端 2s 截止 */
    char out[256];
    ASSERT_EQ(param_bridge_client_request("GET r3.ref", out, sizeof(out)),
              ERR_OK, "concurrent GET must succeed despite slow client: %s", out);
    close(fd);
    param_bridge_server_stop(srv);
    unsetenv(PARAM_BRIDGE_SOCK_ENV);
    PASS();
}


/* ── ⑤ R4：params 变体键 / 嵌套祖先注销 / register_hot 幂等 ── */

static void test_config_r4_params_key_variants(void) {
    TEST("config R4: _pid_kp/PID_KP params variants rejected");
    char path[108];
    snprintf(path, sizeof(path), "/tmp/flow_cfg_r4_%ld.json", (long)getpid());
    /* 下划线前缀变体：旧实现整类跳过、零警告静默落默认值 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":{\"_pid_kp\":1.0}}]}");
    ASSERT(config_load(path) == NULL, "_pid_kp must fail, not silently default");
    /* 大小写变体：旧实现编辑距离 6 只 WARN 放行 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":{\"PID_KP\":1.0}}]}");
    ASSERT(config_load(path) == NULL, "PID_KP case variant must fail");
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":\"{\\\"Cruise_Speed\\\":2.0}\"}]}");
    ASSERT(config_load(path) == NULL, "Cruise_Speed case variant must fail");
    /* 注释白名单在 params 内仍放行 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":{\"_comment\":\"n\",\"_comment_gain\":\"n\","
        "\"_governance\":\"n\",\"pid_kp\":1.0}}]}");
    LauncherConfig* cfg = config_load(path);
    ASSERT(cfg != NULL, "comment whitelist keys in params must load");
    config_free(cfg);
    /* 远离已知集的下划线新键 WARN 放行（可见，不静默） */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":{\"_brand_new_widget_gain\":3}}]}");
    cfg = config_load(path);
    ASSERT(cfg != NULL, "far unknown _key must load with WARN");
    config_free(cfg);
    unlink(path);
    PASS();
}

static int g_r4_ancestor_unreg_rc = 999;
static int g_r4_unrelated_unreg_rc = 999;
static void r4_b_cb(const char* name, ParamValue o, ParamValue n, void* ud) {
    (void)name; (void)o; (void)n; (void)ud;
    /* B 回调里注销祖先帧 A：必须 ERR_BUSY 且不生效 */
    g_r4_ancestor_unreg_rc = param_set_callback("r4.a", NULL, NULL);
    /* 无关参数嵌套注销不受影响 */
    g_r4_unrelated_unreg_rc = param_set_callback("r4.c", NULL, NULL);
}
static void r4_a_cb(const char* name, ParamValue o, ParamValue n, void* ud) {
    (void)name; (void)o; (void)n; (void)ud;
    param_set_float("r4.b", 2.0);   /* 嵌套 SET B */
}
static int g_r4_self_unreg_rc = 999;
static void r4_self_cb(const char* name, ParamValue o, ParamValue n, void* ud) {
    (void)o; (void)n; (void)ud;
    g_r4_self_unreg_rc = param_set_callback(name, NULL, NULL);
}
static int g_r4_reentry_guard = 0;
static int g_r4_reentry_unreg_rc = 999;
static void r4_reentry_cb(const char* name, ParamValue o, ParamValue n,
                          void* ud) {
    (void)o; (void)n; (void)ud;
    if (!g_r4_reentry_guard) {
        g_r4_reentry_guard = 1;
        param_set_float(name, 3.0);   /* 同名重入：祖先+栈顶两份 */
    } else {
        /* 内层注销：祖先帧同名仍在执行，必须 ERR_BUSY */
        g_r4_reentry_unreg_rc = param_set_callback(name, NULL, NULL);
    }
}

static void test_param_r4_nested_ancestor_unregister(void) {
    TEST("param R4: nested ancestor unregister ERR_BUSY");
    ASSERT_EQ(param_register_float("r4.a", 1.0, 0.0, 10.0, "c"), 0, "reg a");
    ASSERT_EQ(param_register_float("r4.b", 1.0, 0.0, 10.0, "c"), 0, "reg b");
    ASSERT_EQ(param_register_float("r4.c", 1.0, 0.0, 10.0, "c"), 0, "reg c");
    ASSERT_EQ(param_set_callback("r4.a", r4_a_cb, NULL), 0, "cb a");
    ASSERT_EQ(param_set_callback("r4.b", r4_b_cb, NULL), 0, "cb b");
    ASSERT_EQ(param_set_callback("r4.c", r4_self_cb, NULL), 0, "cb c");
    g_r4_ancestor_unreg_rc = g_r4_unrelated_unreg_rc = 999;
    ASSERT_EQ(param_set_float("r4.a", 2.0), 0, "set a");
    ASSERT_EQ(g_r4_ancestor_unreg_rc, ERR_BUSY,
              "ancestor unregister must be refused");
    ASSERT(param_is_hot_reload("r4.a"),
           "ancestor callback must survive refused unregister");
    ASSERT_EQ(g_r4_unrelated_unreg_rc, 0,
              "unrelated nested unregister must succeed");
    ASSERT(!param_is_hot_reload("r4.c"), "r4.c cold after nested unregister");
    /* unwind 后回调外注销 A 正常 */
    ASSERT_EQ(param_set_callback("r4.a", NULL, NULL), 0, "unreg a outside");
    ASSERT(!param_is_hot_reload("r4.a"), "r4.a cold after outside unregister");
    ASSERT_EQ(param_set_callback("r4.b", NULL, NULL), 0, "unreg b");
    /* 自注销（栈顶唯一一份）仍放行 */
    ASSERT_EQ(param_register_float("r4.self", 1.0, 0.0, 10.0, "c"), 0, "reg self");
    ASSERT_EQ(param_set_callback("r4.self", r4_self_cb, NULL), 0, "cb self");
    g_r4_self_unreg_rc = 999;
    ASSERT_EQ(param_set_float("r4.self", 2.0), 0, "set self");
    ASSERT_EQ(g_r4_self_unreg_rc, 0, "self unregister must succeed");
    ASSERT(!param_is_hot_reload("r4.self"), "cold after self unregister");
    /* 同名重入内层注销：祖先帧同名，ERR_BUSY */
    ASSERT_EQ(param_register_float("r4.re", 1.0, 0.0, 10.0, "c"), 0, "reg re");
    ASSERT_EQ(param_set_callback("r4.re", r4_reentry_cb, NULL), 0, "cb re");
    g_r4_reentry_guard = 0;
    g_r4_reentry_unreg_rc = 999;
    ASSERT_EQ(param_set_float("r4.re", 2.0), 0, "set re");
    ASSERT_EQ(g_r4_reentry_unreg_rc, ERR_BUSY,
              "reentrant same-name unregister must be refused");
    ASSERT(param_is_hot_reload("r4.re"), "reentry callback must survive");
    ASSERT_EQ(param_set_callback("r4.re", NULL, NULL), 0, "unreg re outside");
    PASS();
}

static void test_param_r4_register_hot_idempotent(void) {
    TEST("param R4: register_float_hot idempotent claim");
    ASSERT_EQ(param_register_float_hot("r4.hot", 1.0, 0.0, 10.0, "c"), 0,
              "register hot 1");
    ASSERT(param_is_hot_reload("r4.hot"), "hot after register");
    /* 节点 re-init 重复注册：不得累加声明 */
    ASSERT_EQ(param_register_float_hot("r4.hot", 1.0, 0.0, 10.0, "c"), 0,
              "register hot 2 (re-init)");
    ASSERT_EQ(param_register_float_hot("r4.hot", 1.0, 0.0, 10.0, "c"), 0,
              "register hot 3 (re-init)");
    /* R6：匿名 disable 动不了 owned 声明；同 owner 取回 token 释放 */
    ASSERT(param_disable_hot_reload("r4.hot") != 0,
           "anonymous disable must not release owned claim");
    ASSERT(param_is_hot_reload("r4.hot"), "owned claim survives anon disable");
    uint64_t tok = 0, tok2 = 0;
    ASSERT_EQ(param_register_float_hot_owned("r4.hot", 1.0, 0.0, 10.0, "c",
                                             "r4", &tok), 0, "owned token");
    ASSERT_EQ(param_register_float_hot_owned("r4.hot", 1.0, 0.0, 10.0, "c",
                                             "r4", &tok2), 0, "owned token again");
    ASSERT(tok != 0 && tok == tok2, "same owner idempotent same token");
    ASSERT_EQ(param_disable_hot_reload_owned("r4.hot", tok), 0,
              "single owned release");
    ASSERT(!param_is_hot_reload("r4.hot"),
           "one release after repeated register_hot must go cold (no leak)");
    ASSERT(param_disable_hot_reload("r4.hot") != 0,
           "disable with no claim must error");
    /* 释放后可重新声明 */
    ASSERT_EQ(param_register_float_hot("r4.hot", 1.0, 0.0, 10.0, "c"), 0,
              "re-register hot after disable");
    ASSERT(param_is_hot_reload("r4.hot"), "hot again after re-register");
    /* enable 账与 register 账并存：disable 先释放 enable 账 */
    ASSERT_EQ(param_enable_hot_reload("r4.hot"), 0, "enable claim");
    ASSERT_EQ(param_disable_hot_reload("r4.hot"), 0, "disable enable claim");
    ASSERT(param_is_hot_reload("r4.hot"),
           "register claim must keep hot after enable released");
    ASSERT_EQ(param_register_float_hot_owned("r4.hot", 1.0, 0.0, 10.0, "c",
                                             "r4", &tok), 0, "owned token 2");
    ASSERT_EQ(param_disable_hot_reload_owned("r4.hot", tok), 0,
              "release register claim with token");
    ASSERT(!param_is_hot_reload("r4.hot"), "cold after both claims released");
    PASS();
}

static void test_config_strict(void) {
    TEST("config strict: typos/enums/types rejected with field name");
    char path[108];
    snprintf(path, sizeof(path), "/tmp/flow_cfg_test_%ld.json", (long)getpid());

    /* 合法配置（含 _comment 白名单；未知字段 R2 起失败，见下方负例） */
    ASSERT_EQ(write_temp_config(path,
        "{\"_comment\":\"x\",\"profile\":\"hw\","
        "\"scheduler\":{\"mode\":\"classic\",\"worker_threads\":2,\"tick_us\":500},"
        "\"processes\":[{\"name\":\"a\",\"library_path\":\"liba.so\","
        "\"auto_start\":true,\"params\":{\"k\":1},"
        "\"publish\":[{\"topic\":\"t\",\"type\":\"T\","
        "\"qos\":{\"depth\":4,\"policy\":\"drop_oldest\","
        "\"reliability\":\"reliable\"}}],"
        "\"subscribe\":[\"s\"],\"depends\":[]}]}"), 0, "write cfg failed");
    LauncherConfig* cfg = config_load(path);
    ASSERT(cfg != NULL, "valid config must load");
    ASSERT(cfg->scheduler.mode == 0, "classic mode not applied");
    ASSERT(strcmp(cfg->profile, "hw") == 0, "profile not applied");
    ASSERT(cfg->process_count == 1, "process count wrong");
    ASSERT(cfg->processes[0].publish_count == 1, "publish parse wrong");
    /* save/load 往返保留 profile 与 mode */
    char path2[120];
    snprintf(path2, sizeof(path2), "%s.out", path);
    ASSERT_EQ(config_save(cfg, path2), 0, "config_save failed");
    LauncherConfig* cfg2 = config_load(path2);
    ASSERT(cfg2 != NULL, "saved config must reload");
    ASSERT(strcmp(cfg2->profile, "hw") == 0, "profile lost in save roundtrip");
    ASSERT(cfg2->scheduler.mode == 0, "mode lost in save roundtrip");
    config_free(cfg);
    config_free(cfg2);
    unlink(path2);

    /* scheduler.mode 拼写错误：不得静默切 classic */
    write_temp_config(path, "{\"scheduler\":{\"mode\":\"choreoo\"},\"processes\":[]}");
    ASSERT(config_load(path) == NULL, "mode typo must fail load");
    /* profile 非法 */
    write_temp_config(path, "{\"profile\":\"hww\",\"processes\":[]}");
    ASSERT(config_load(path) == NULL, "bad profile must fail load");
    /* 已知字段类型错误 */
    write_temp_config(path, "{\"log_level\":\"high\",\"processes\":[]}");
    ASSERT(config_load(path) == NULL, "wrong type must fail load");
    /* 数值越界 */
    write_temp_config(path,
        "{\"scheduler\":{\"mode\":\"choreo\",\"worker_threads\":-2},\"processes\":[]}");
    ASSERT(config_load(path) == NULL, "negative worker_threads must fail");
    /* processes 非数组 */
    write_temp_config(path, "{\"processes\":{\"name\":\"a\"}}");
    ASSERT(config_load(path) == NULL, "non-array processes must fail");
    /* 进程缺 library_path / 空 name */
    write_temp_config(path, "{\"processes\":[{\"name\":\"a\"}]}");
    ASSERT(config_load(path) == NULL, "missing library_path must fail");
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"\",\"library_path\":\"liba.so\"}]}");
    ASSERT(config_load(path) == NULL, "empty name must fail");
    /* 重名进程：WARN 点名不失败（存量 windows 配置有重复条目，见报告） */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"liba.so\"},"
        "{\"name\":\"a\",\"library_path\":\"libb.so\"}]}");
    LauncherConfig* dup = config_load(path);
    ASSERT(dup != NULL && dup->process_count == 2,
           "duplicate name loads with WARN until stock config deduped");
    config_free(dup);
    /* scheduling.priority 拼写错误 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"liba.so\","
        "\"scheduling\":{\"priority\":\"hihg\"}}]}");
    ASSERT(config_load(path) == NULL, "priority typo must fail");
    /* cpu_affinity 越界（旧实现移位 UB） */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"liba.so\","
        "\"scheduling\":{\"cpu_affinity\":[0,64]}}]}");
    ASSERT(config_load(path) == NULL, "cpu index 64 must fail");
    /* params 类型错误 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"liba.so\","
        "\"params\":42}]}");
    ASSERT(config_load(path) == NULL, "numeric params must fail");
    /* 畸形 JSON / 文件不存在 */
    write_temp_config(path, "{not json");
    ASSERT(config_load(path) == NULL, "malformed JSON must fail");
    unlink(path);
    ASSERT(config_load(path) == NULL, "missing file must fail");
    PASS();
}


/* ── ⑤ R5：嵌套内层键 / get_entry 快照 / 键表漂移门禁 ── */

static void test_config_r5_nested_params_keys(void) {
    TEST("config R5: nested params inner keys checked recursively");
    char path[108];
    snprintf(path, sizeof(path), "/tmp/flow_cfg_r5_%ld.json", (long)getpid());
    /* R4 可靠性席探针原样：内层 _pid_kp 旧实现 LOADED 零检查 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":{\"pid\":{\"_pid_kp\":1}}}]}");
    ASSERT(config_load(path) == NULL, "nested _pid_kp must fail");
    /* 数组元素对象内层大小写变体同样拒绝 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":{\"topics\":[{\"topic\":\"t\",\"PID_KP\":1}]}}]}");
    ASSERT(config_load(path) == NULL, "array inner PID_KP must fail");
    /* 字符串形态嵌套同样递归 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":\"{\\\"pid\\\":{\\\"cruise_sped\\\":2}}\"}]}");
    ASSERT(config_load(path) == NULL, "string-form nested typo must fail");
    /* 存量嵌套形态（pem_runtime）合法加载：内层键已入已知表 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\","
        "\"params\":{\"pem_runtime\":{\"schema_version\":1,\"topics\":["
        "{\"topic\":\"sensor/gps\",\"kind\":\"gps\",\"priority\":\"metric\","
        "\"heartbeat_timeout_ms\":200}]}}}]}");
    LauncherConfig* cfg = config_load(path);
    ASSERT(cfg != NULL, "legit nested pem_runtime params must load");
    config_free(cfg);
    /* 超深度嵌套明确失败，不静默跳过内层 */
    char deep[1024];
    int off = snprintf(deep, sizeof(deep),
        "{\"processes\":[{\"name\":\"a\",\"library_path\":\"x\",\"params\":");
    for (int i = 0; i < 12; i++)
        off += snprintf(deep + off, sizeof(deep) - (size_t)off,
                        "{\"brand_new_layer_%d\":", i);
    off += snprintf(deep + off, sizeof(deep) - (size_t)off, "1");
    for (int i = 0; i < 12; i++)
        off += snprintf(deep + off, sizeof(deep) - (size_t)off, "}");
    snprintf(deep + off, sizeof(deep) - (size_t)off, "}]}");
    write_temp_config(path, deep);
    ASSERT(config_load(path) == NULL, "over-deep params nesting must fail");
    unlink(path);
    PASS();
}

static void test_param_r5_get_entry_snapshot(void) {
    TEST("param R5: get_entry returns detached snapshot, not internal ptr");
    ASSERT_EQ(param_register_float("r5.snap", 1.0, 0.0, 10.0, "c"), 0, "reg");
    const ParamEntry* snap = param_get_entry("r5.snap");
    ASSERT(snap != NULL, "snapshot must exist");
    ASSERT(snap->current_value.float_val == 1.0, "snapshot value");
    /* cast 改快照不得污染 registry（旧内部指针可绕派发锁改回调） */
    ParamEntry* mut = (ParamEntry*)snap;
    mut->current_value.float_val = 9.0;
    mut->on_change = (ParamChangeCallback)(uintptr_t)0x1;
    mut->hot_reload = true;
    ParamEntry copy;
    ASSERT_EQ(param_get_entry_copy("r5.snap", &copy), ERR_OK, "copy");
    ASSERT(copy.current_value.float_val == 1.0,
           "registry value must be unaffected by snapshot mutation");
    ASSERT(copy.on_change == NULL, "registry callback must be unaffected");
    ASSERT(!copy.hot_reload, "registry hot flag must be unaffected");
    /* SET 后再取快照看到新值（快照是拷贝时点状态，非活视图） */
    ASSERT_EQ(param_set_float("r5.snap", 2.0), 0, "set");
    snap = param_get_entry("r5.snap");
    ASSERT(snap && snap->current_value.float_val == 2.0,
           "fresh snapshot must see new value");
    ASSERT(param_get_entry("r5.no_such") == NULL, "missing -> NULL");
    PASS();
}

/* 漂移门禁辅助：递归收集 params 全部键（顶层+嵌套） */
static char g_r5_stock_keys[512][64];
static int g_r5_stock_key_count = 0;
static int g_r5_collect_overflow = 0;
/* 节点-顶层键对（R6 绑键表双向对账） */
static char g_r6_stock_pairs[512][128];
static int g_r6_stock_pair_count = 0;
static void r6_collect_pair(const char* node_name, const char* key) {
    char pair[128];
    if (snprintf(pair, sizeof(pair), "%s\x1f%s", node_name, key) >=
        (int)sizeof(pair)) { g_r5_collect_overflow = 1; return; }
    for (int i = 0; i < g_r6_stock_pair_count; i++)
        if (strcmp(g_r6_stock_pairs[i], pair) == 0) return;
    if (g_r6_stock_pair_count >= 512) { g_r5_collect_overflow = 1; return; }
    snprintf(g_r6_stock_pairs[g_r6_stock_pair_count++], 128, "%s", pair);
}
static void r5_collect_keys(const cJSON* node) {
    if (cJSON_IsObject(node)) {
        const cJSON* child;
        cJSON_ArrayForEach(child, node) {
            /* 注释子树整棵跳过，与 check_params_keys 同口径
             * （R6：旧收集递归进注释值，_comment 写成对象时
             * config_load 放行、门禁假红）。 */
            if (child->string &&
                (strcmp(child->string, "_comment") == 0 ||
                 strncmp(child->string, "_comment_", 9) == 0 ||
                 strcmp(child->string, "_governance") == 0))
                continue;
            if (child->string) {
                if (strlen(child->string) >= 64)
                    g_r5_collect_overflow = 1;
                int seen = 0;
                for (int i = 0; i < g_r5_stock_key_count; i++)
                    if (strcmp(g_r5_stock_keys[i], child->string) == 0)
                        seen = 1;
                if (!seen) {
                    if (g_r5_stock_key_count >= 512)
                        g_r5_collect_overflow = 1;
                    else
                        snprintf(g_r5_stock_keys[g_r5_stock_key_count++],
                                 64, "%s", child->string);
                }
            }
            r5_collect_keys(child);
        }
    } else if (cJSON_IsArray(node)) {
        const cJSON* item;
        cJSON_ArrayForEach(item, node) r5_collect_keys(item);
    }
}

static void test_config_r5_known_keys_drift_gate(void) {
    TEST("config R5: known params keys drift gate vs stock pipelines");
    /* 表本身：字典序、无重复、at/is_known 一致 */
    int n = config_params_known_key_count();
    ASSERT(n > 100, "known key table must be populated (%d)", n);
    for (int i = 0; i < n; i++) {
        const char* k = config_params_known_key_at(i);
        ASSERT(k != NULL && config_params_key_is_known(k),
               "known key %d must round-trip", i);
        if (i > 0)
            ASSERT(strcmp(config_params_known_key_at(i - 1), k) < 0,
                   "known table must be sorted unique at %s", k);
    }
    ASSERT(config_params_known_key_at(-1) == NULL, "at(-1) NULL");
    ASSERT(config_params_known_key_at(n) == NULL, "at(n) NULL");
    ASSERT(!config_params_key_is_known("pid_kpp"), "typo not known");
    ASSERT(!config_params_key_is_known(NULL), "NULL not known");
    /* 定位存量 config 目录：CMake 传源目录（R6，不绑 cwd 猜测；
     * out-of-tree 构建/工作目录变化不再假红），相对路径兜底。 */
#ifdef KUN_SOURCE_DIR
    const char* dirs[] = {KUN_SOURCE_DIR "/config", "config",
                          "../config", "../../config"};
#else
    const char* dirs[] = {"config", "../config", "../../config"};
#endif
    const char* dir = NULL;
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        char probe[256];
        snprintf(probe, sizeof(probe), "%s/pipeline.json", dirs[i]);
        if (access(probe, R_OK) == 0) { dir = dirs[i]; break; }
    }
    ASSERT(dir != NULL, "stock config dir must be findable from CTest cwd");
    DIR* d = opendir(dir);
    ASSERT(d != NULL, "opendir stock config");
    g_r5_stock_key_count = 0;
    g_r5_collect_overflow = 0;
    g_r6_stock_pair_count = 0;
    int files = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        size_t len = strlen(ent->d_name);
        if (strncmp(ent->d_name, "pipeline", 8) != 0 || len < 5 ||
            strcmp(ent->d_name + len - 5, ".json") != 0)
            continue;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        /* 存量必须仍可加载（严格化不误伤） */
        LauncherConfig* cfg = config_load(path);
        ASSERT(cfg != NULL, "stock %s must load", path);
        config_free(cfg);
        FILE* f = fopen(path, "rb");
        ASSERT(f != NULL, "open %s", path);
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        char* buf = malloc((size_t)sz + 1);
        ASSERT(buf && fread(buf, 1, (size_t)sz, f) == (size_t)sz,
               "read %s", path);
        fclose(f);
        buf[sz] = '\0';
        cJSON* root = cJSON_Parse(buf);
        free(buf);
        ASSERT(root != NULL, "parse %s", path);
        const cJSON* procs = cJSON_GetObjectItemCaseSensitive(root, "processes");
        const cJSON* proc;
        cJSON_ArrayForEach(proc, procs) {
            const cJSON* jname =
                cJSON_GetObjectItemCaseSensitive(proc, "name");
            const char* node_name =
                (jname && cJSON_IsString(jname)) ? jname->valuestring : "?";
            const cJSON* prm = cJSON_GetObjectItemCaseSensitive(proc, "params");
            const cJSON* top = NULL;
            cJSON* pj = NULL;
            if (cJSON_IsObject(prm)) {
                top = prm;
            } else if (cJSON_IsString(prm) && prm->valuestring) {
                pj = cJSON_Parse(prm->valuestring);
                top = pj;
            }
            if (top) {
                r5_collect_keys(top);
                const cJSON* child;
                cJSON_ArrayForEach(child, top) {
                    if (!child->string) continue;
                    if (strcmp(child->string, "_comment") == 0 ||
                        strncmp(child->string, "_comment_", 9) == 0 ||
                        strcmp(child->string, "_governance") == 0)
                        continue;
                    r6_collect_pair(node_name, child->string);
                }
            }
            if (pj) cJSON_Delete(pj);
        }
        cJSON_Delete(root);
        files++;
    }
    closedir(d);
    ASSERT(files >= 7, "must scan >=7 stock pipelines (%d)", files);
    /* 双向对账：存量键全在表内（新键未补表即红），表内键全在
     * 存量出现（删键未删表即红）——漂移不再靠人肉记得。 */
    for (int i = 0; i < g_r5_stock_key_count; i++)
        ASSERT(config_params_key_is_known(g_r5_stock_keys[i]),
               "stock params key '%s' missing from known table "
               "(add it to kKnownParamsKeys)", g_r5_stock_keys[i]);
    /* 波4预登记例外（命名、非整类放行）：geometry_max_age_ms 属
     * ⑧ data_recorder，节点消费但存量 pipeline 未写，先登记进
     * 已知表+绑键表。例外须自证仍未进存量：一旦存量出现该键，
     * 本断言变红，提示删例外恢复双向对账，不许例外悄悄变永久。
     * （expected_heartbeat_nodes 例外已于波6 ③ 合入、存量 7 份
     * pipeline 带键后删除，恢复双向对账。） */
    static const char* const kPreregisteredKeys[] = {
        "geometry_max_age_ms",
        /* state_file 属 monitor 且仍被消费（params 兜底、
         * scenario_regression 隔离写 params），但存量 pipeline
         * 故意不写：拓扑路径 env 单源（FLOW_TOPOLOGY_FILE /
         * FLOWENGINE_STATE_FILE），写死默认路径曾覆写隔离路径
         * 致 demo 44s 自 cleanup（2026-12-21）。例外自证未进
         * 存量，进存量即红提示删例外。 */
        "state_file",
    };
    for (size_t e = 0; e < sizeof(kPreregisteredKeys) /
                               sizeof(kPreregisteredKeys[0]); e++) {
        ASSERT(config_params_key_is_known(kPreregisteredKeys[e]),
               "pre-registered key '%s' must be in known table",
               kPreregisteredKeys[e]);
        int in_stock = 0;
        for (int j = 0; j < g_r5_stock_key_count; j++)
            if (strcmp(g_r5_stock_keys[j], kPreregisteredKeys[e]) == 0)
                in_stock = 1;
        ASSERT(!in_stock,
               "pre-registered key '%s' now in stock pipelines: "
               "remove its drift-gate exception",
               kPreregisteredKeys[e]);
    }
    ASSERT(config_params_key_belongs_to_node(
               "monitor", "expected_heartbeat_nodes"),
           "expected_heartbeat_nodes bound to monitor");
    ASSERT(config_params_key_belongs_to_node(
               "data_recorder", "geometry_max_age_ms"),
           "geometry_max_age_ms bound to data_recorder");
    for (int i = 0; i < n; i++) {
        const char* k = config_params_known_key_at(i);
        int seen = 0;
        for (int j = 0; j < g_r5_stock_key_count; j++)
            if (strcmp(g_r5_stock_keys[j], k) == 0) seen = 1;
        if (!seen)
            for (size_t e = 0; e < sizeof(kPreregisteredKeys) /
                                       sizeof(kPreregisteredKeys[0]); e++)
                if (strcmp(kPreregisteredKeys[e], k) == 0) seen = 1;
        ASSERT(seen, "known key '%s' no longer in stock pipelines "
                     "(remove it from kKnownParamsKeys)", k);
    }
    ASSERT(!g_r5_collect_overflow,
           "drift gate collect overflow (raise caps, do not truncate)");
    /* R6 节点绑键表双向对账：存量节点-顶层键对全在表内，
     * 表内对全在存量出现（manual_drive 空集除外，其节点须在表）。 */
    int nn = config_params_node_count();
    ASSERT(nn >= 32, "node binding table populated (%d)", nn);
    ASSERT(config_params_node_key_count("manual_drive") == 0,
           "manual_drive empty key set in table");
    ASSERT(config_params_node_key_count("no_such_node_r6") == -1,
           "unknown node -> -1");
    for (int i = 0; i < g_r6_stock_pair_count; i++) {
        char node_name[64], key[64];
        const char* sep = strchr(g_r6_stock_pairs[i], '\x1f');
        ASSERT(sep != NULL, "pair format");
        snprintf(node_name, sizeof(node_name), "%.*s",
                 (int)(sep - g_r6_stock_pairs[i]), g_r6_stock_pairs[i]);
        snprintf(key, sizeof(key), "%s", sep + 1);
        ASSERT(config_params_key_belongs_to_node(node_name, key),
               "stock pair %s/%s missing from node binding table "
               "(add it to kNodeParamsKeys)", node_name, key);
    }
    for (int i = 0; i < nn; i++) {
        const char* node_name = config_params_node_at(i);
        ASSERT(node_name != NULL, "node at %d", i);
        int kc = config_params_node_key_count(node_name);
        for (int j = 0; j < kc; j++) {
            const char* key = config_params_node_key_at(node_name, j);
            char pair[128];
            snprintf(pair, sizeof(pair), "%s\x1f%s", node_name, key);
            int seen = 0;
            for (int t = 0; t < g_r6_stock_pair_count; t++)
                if (strcmp(g_r6_stock_pairs[t], pair) == 0) seen = 1;
            /* 波4预登记对例外（同上命名一对，进存量后删例外；
             * monitor/expected_heartbeat_nodes 已于波6删例外） */
            if (!seen &&
                ((strcmp(node_name, "data_recorder") == 0 &&
                  strcmp(key, "geometry_max_age_ms") == 0) ||
                 (strcmp(node_name, "monitor") == 0 &&
                  strcmp(key, "state_file") == 0)))
                seen = 1;
            ASSERT(seen, "binding pair %s/%s no longer in stock "
                         "(remove it from kNodeParamsKeys)",
                   node_name, key);
        }
    }
    PASS();
}


/* ── ⑤ R6：节点绑键 / hot owner / flow_registry 重名 / auto_tuner ── */

static void test_config_r6_node_key_binding(void) {
    TEST("config R6: params top-level keys bound to node");
    char path[108];
    snprintf(path, sizeof(path), "/tmp/flow_cfg_r6_%ld.json", (long)getpid());
    /* 键拼对写错节点：control 的 pid_kp 进 behavior_planner 须失败 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"behavior_planner\","
        "\"library_path\":\"x\",\"params\":{\"pid_kp\":1.0}}]}");
    ASSERT(config_load(path) == NULL,
           "pid_kp under behavior_planner must fail (wrong node)");
    /* 字符串形态同样绑键 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"behavior_planner\","
        "\"library_path\":\"x\",\"params\":\"{\\\"pid_kp\\\":1.0}\"}]}");
    ASSERT(config_load(path) == NULL,
           "string-form pid_kp under behavior_planner must fail");
    /* 嵌套通用键写到顶层须失败 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"control\",\"library_path\":\"x\","
        "\"params\":{\"kind\":\"x\"}}]}");
    ASSERT(config_load(path) == NULL,
           "nested-only key kind at top level must fail");
    /* 空集节点写单归属已知键须失败 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"manual_drive\","
        "\"library_path\":\"x\",\"params\":{\"pid_kp\":1.0}}]}");
    ASSERT(config_load(path) == NULL,
           "single-owner key under manual_drive (empty set) must fail");
    /* 多归属通用键写到表外节点 WARN 放行（monitor 真消费
     * frequency_hz、存量没写，pem_smoke 生成配置实测形态） */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"monitor\",\"library_path\":\"x\","
        "\"params\":{\"mode\":\"production\",\"frequency_hz\":2}}]}");
    LauncherConfig* gcfg = config_load(path);
    ASSERT(gcfg != NULL, "generic frequency_hz under monitor must load");
    config_free(gcfg);
    /* 本节点键合法 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"control\",\"library_path\":\"x\","
        "\"params\":{\"pid_kp\":1.0,\"target_speed\":9.0}}]}");
    LauncherConfig* cfg = config_load(path);
    ASSERT(cfg != NULL, "control own keys must load");
    config_free(cfg);
    /* 未知新键（节点代码新消费、未进存量）WARN 放行不误杀 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"behavior_planner\","
        "\"library_path\":\"x\",\"params\":{\"acc_standoff\":5.0}}]}");
    cfg = config_load(path);
    ASSERT(cfg != NULL, "unknown new key under known node must load (WARN)");
    config_free(cfg);
    /* 表外节点只走全局门 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"my_custom_node\","
        "\"library_path\":\"x\",\"params\":{\"pid_kp\":1.0}}]}");
    cfg = config_load(path);
    ASSERT(cfg != NULL, "unknown node keeps global gate only");
    config_free(cfg);
    unlink(path);
    PASS();
}

static void r6_cb(const char* name, ParamValue o, ParamValue n, void* ud) {
    (void)name; (void)o; (void)n; (void)ud;
}

static void test_param_r6_hot_owner(void) {
    TEST("param R6: hot owned claims need token to release");
    ASSERT_EQ(param_register_float("r6.owned", 1.0, 0.0, 10.0, "c"), 0, "reg");
    uint64_t tok_a = 0, tok_b = 0;
    ASSERT_EQ(param_enable_hot_reload_owned("r6.owned", "owner_a", &tok_a),
              0, "owned a");
    ASSERT_EQ(param_enable_hot_reload_owned("r6.owned", "owner_b", &tok_b),
              0, "owned b");
    ASSERT(tok_a != 0 && tok_b != 0 && tok_a != tok_b, "distinct tokens");
    /* 匿名 disable 动不了 owned 声明 */
    ASSERT(param_disable_hot_reload("r6.owned") != 0,
           "anon disable must not release owned");
    ASSERT(param_is_hot_reload("r6.owned"), "still hot");
    /* 错 token 释放被拒、声明保留 */
    ASSERT_EQ(param_disable_hot_reload_owned("r6.owned", tok_a ^ 0xFF),
              ERR_PERM, "wrong token refused");
    ASSERT(param_is_hot_reload("r6.owned"), "claim survives wrong token");
    ASSERT_EQ(param_disable_hot_reload_owned("r6.owned", tok_a), 0,
              "release a");
    ASSERT(param_is_hot_reload("r6.owned"), "b claim keeps hot");
    ASSERT_EQ(param_disable_hot_reload_owned("r6.owned", tok_b), 0,
              "release b");
    ASSERT(!param_is_hot_reload("r6.owned"), "cold after both released");
    /* 回调注销须出示注册 user_data */
    int marker = 0;
    ASSERT_EQ(param_set_callback("r6.owned", r6_cb, &marker), 0, "cb reg");
    ASSERT_EQ(param_set_callback("r6.owned", NULL, NULL), ERR_PERM,
              "unregister with wrong user_data refused");
    ASSERT(param_is_hot_reload("r6.owned"), "callback claim survives");
    ASSERT_EQ(param_set_callback("r6.owned", NULL, &marker), 0,
              "unregister with owner user_data");
    ASSERT(!param_is_hot_reload("r6.owned"), "cold after cb unregister");
    PASS();
}

static void test_flow_registry_r6_conflicts(void) {
    TEST("flow_registry R6: duplicate registration conflicts refused");
    const char* in1[] = {"vehicle/state", NULL};
    const char* in2[] = {"sensor/lidar", NULL};
    ASSERT_EQ(flow_registry_register_task("r6_task", "d", "liba.so",
                                          in1, NULL, NULL), 0, "task reg");
    ASSERT_EQ(flow_registry_register_task("r6_task", "d2", "liba.so",
                                          in1, NULL, NULL), 0,
              "identical task re-register idempotent");
    ASSERT_EQ(flow_registry_register_task("r6_task", "d", "libb.so",
                                          in1, NULL, NULL), ERR_BUSY,
              "different plugin refused");
    ASSERT_EQ(flow_registry_register_task("r6_task", "d", "liba.so",
                                          in2, NULL, NULL), ERR_BUSY,
              "different inputs refused");
    const TaskMeta* t = flow_registry_get_task("r6_task");
    ASSERT(t && strcmp(t->plugin, "liba.so") == 0 &&
           t->input_count == 1 &&
           strcmp(t->inputs[0], "vehicle/state") == 0,
           "original task preserved after conflicts");
    /* topic：0/NULL 未指定可补齐，已指定冲突拒绝 */
    ASSERT_EQ(flow_registry_register_topic("r6/topic", 0, NULL), 0,
              "topic unspecified");
    TopicQos qos;
    memset(&qos, 0, sizeof(qos));
    qos.depth = 8;
    ASSERT_EQ(flow_registry_register_topic("r6/topic", 0x1234, &qos), 0,
              "topic fill type/qos");
    ASSERT_EQ(flow_registry_register_topic("r6/topic", 0x9999, &qos),
              ERR_BUSY, "topic type conflict refused");
    ASSERT_EQ(flow_registry_register_topic("r6/topic", 0, NULL), 0,
              "topic unspecified again idempotent");
    const TopicMeta* tm = flow_registry_get_topic("r6/topic");
    ASSERT(tm && tm->type_id == 0x1234 && tm->qos.depth == 8,
           "original topic preserved");
    /* plugin / schema 冲突 */
    const char* tasks[] = {"r6_task", NULL};
    ASSERT_EQ(flow_registry_register_plugin("r6_plugin", NULL, NULL, NULL),
              0, "plugin unspecified");
    ASSERT_EQ(flow_registry_register_plugin("r6_plugin", "liba.so",
                                            tasks, NULL), 0,
              "plugin fill path/tasks");
    ASSERT_EQ(flow_registry_register_plugin("r6_plugin", "libb.so",
                                            tasks, NULL), ERR_BUSY,
              "plugin path conflict refused");
    ASSERT_EQ(flow_registry_register_schema("r6/topic", 64, "R6Frame"), 0,
              "schema reg");
    ASSERT_EQ(flow_registry_register_schema("r6/topic", 64, "R6Frame"), 0,
              "schema identical idempotent");
    ASSERT_EQ(flow_registry_register_schema("r6/topic", 128, "R6Frame"),
              ERR_BUSY, "schema size conflict refused");
    ASSERT_EQ(msg_schema_register("r6/msg", 32, "R6Msg"), 0, "msg schema");
    ASSERT_EQ(msg_schema_register("r6/msg", 32, "R6Msg"), 0,
              "msg schema idempotent");
    ASSERT_EQ(msg_schema_register("r6/msg", 64, "R6Msg"), ERR_BUSY,
              "msg schema conflict refused");
    PASS();
}

static void test_auto_tuner_r6_contract(void) {
    TEST("auto_tuner R6: duplicate/validation contract");
    auto_tuner_init(NULL);
    ASSERT_EQ(auto_tuner_register("r6_node", TUNE_CONSERVATIVE, 10.0, 100.0),
              0, "register");
    ASSERT_EQ(auto_tuner_register("r6_node", TUNE_CONSERVATIVE, 10.0, 100.0),
              0, "identical re-register idempotent");
    ASSERT_EQ(auto_tuner_register("r6_node", TUNE_AGGRESSIVE, 10.0, 100.0),
              ERR_BUSY, "different strategy refused");
    ASSERT_EQ(auto_tuner_register("r6_node", TUNE_CONSERVATIVE, 10.0, 50.0),
              ERR_BUSY, "different max_hz refused");
    ASSERT(auto_tuner_register("r6_bad", TUNE_CONSERVATIVE, NAN, 100.0) != 0,
           "NaN init_hz refused");
    ASSERT(auto_tuner_register("r6_bad", TUNE_CONSERVATIVE, 200.0, 100.0) != 0,
           "init>max refused");
    ASSERT(auto_tuner_register("r6_name_way_too_long_for_entry_xx",
                               TUNE_CONSERVATIVE, 10.0, 100.0) != 0,
           "overlong name refused, not truncated");
    PASS();
}


/* ── ⑤ R7：锁泄漏 / 新注册截断 / library 身份 / list 总数 ── */

static void test_registry_r7_reject_then_usable(void) {
    TEST("registry R7: overlong rejected, registry still usable");
    char long_name[96];
    memset(long_name, 'x', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';
    /* R6 两席探针原样：超长 task 拒绝后第二次注册挂死（锁泄漏） */
    ASSERT_EQ(flow_registry_register_task(long_name, "d", "liba.so",
                                          NULL, NULL, NULL),
              ERR_INVALID_PARAM, "overlong task name refused");
    ASSERT_EQ(flow_registry_register_task("r7_after_reject", "d",
                                          "liba.so", NULL, NULL, NULL),
              0, "registry usable after task rejection (no lock leak)");
    ASSERT_EQ(msg_schema_register(long_name, 32, "R7Msg"),
              ERR_INVALID_PARAM, "overlong schema topic refused");
    ASSERT_EQ(msg_schema_register("r7/after_reject", 32, "R7Msg"), 0,
              "msg_schema usable after rejection (no lock leak)");
    ASSERT_EQ(flow_registry_register_schema(long_name, 32, "R7Msg"),
              ERR_INVALID_PARAM, "overlong flow schema refused");
    ASSERT_EQ(flow_registry_register_topic("r7/after_reject", 0, NULL), 0,
              "flow_registry usable after schema rejection");
    /* 新注册列表超量/超长拒绝不截断（R6 只覆盖重名路径） */
    const char* many[] = {"a","b","c","d","e","f","g","h","i","j","k","l",
                          "m","n","o","p","q",NULL};
    ASSERT_EQ(flow_registry_register_task("r7_many_inputs", "d", "liba.so",
                                          many, NULL, NULL),
              ERR_INVALID_PARAM, "17 inputs refused, not truncated to 16");
    ASSERT(flow_registry_get_task("r7_many_inputs") == NULL,
           "rejected task not half-registered");
    char long_entry[80];
    memset(long_entry, 'y', sizeof(long_entry) - 1);
    long_entry[sizeof(long_entry) - 1] = '\0';
    const char* long_list[] = {long_entry, NULL};
    ASSERT_EQ(flow_registry_register_task("r7_long_input", "d", "liba.so",
                                          long_list, NULL, NULL),
              ERR_INVALID_PARAM, "overlong input entry refused");
    ASSERT_EQ(flow_registry_register_plugin("r7_plugin_many", "liba.so",
                                            many, NULL),
              ERR_INVALID_PARAM, "plugin 17 tasks refused, not truncated");
    ASSERT_EQ(flow_registry_register_plugin("r7_plugin_long", "liba.so",
                                            long_list, NULL),
              ERR_INVALID_PARAM, "plugin overlong task entry refused");
    char long_desc[300];
    memset(long_desc, 'z', sizeof(long_desc) - 1);
    long_desc[sizeof(long_desc) - 1] = '\0';
    ASSERT_EQ(flow_registry_register_task("r7_long_desc", long_desc,
                                          "liba.so", NULL, NULL, NULL),
              ERR_INVALID_PARAM, "overlong description refused");
    /* 拒绝后仍可用 + 恰好上限合法 */
    const char* sixteen[] = {"a","b","c","d","e","f","g","h","i","j","k","l",
                             "m","n","o","p",NULL};
    ASSERT_EQ(flow_registry_register_task("r7_sixteen_inputs", "d", "liba.so",
                                          sixteen, NULL, NULL),
              0, "exactly 16 inputs loads");
    const TaskMeta* t16 = flow_registry_get_task("r7_sixteen_inputs");
    ASSERT(t16 && t16->input_count == 16, "16 inputs recorded");
    PASS();
}

static void test_config_r7_library_identity(void) {
    TEST("config R7: key binding follows library, not instance name");
    char path[108];
    snprintf(path, sizeof(path), "/tmp/flow_cfg_r7_%ld.json", (long)getpid());
    /* 改名：my_behavior 跑 behavior 库，pid_kp 仍须失败 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"my_behavior\","
        "\"library_path\":\"build/lib/libbehavior_planner_node.so\","
        "\"params\":{\"pid_kp\":1.0}}]}");
    ASSERT(config_load(path) == NULL,
           "renamed behavior instance + pid_kp must fail");
    /* 多实例：control_2 跑 control 库，cruise_speed（waypoint 单归属）失败 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"control_2\","
        "\"library_path\":\"build/lib/libcontrol_node.so\","
        "\"params\":{\"cruise_speed\":1.0}}]}");
    ASSERT(config_load(path) == NULL,
           "control_2 (control lib) + cruise_speed must fail");
    /* 冒名：name=control 跑 behavior 库，pid_kp 失败 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"control\","
        "\"library_path\":\"build/lib/libbehavior_planner_node.so\","
        "\"params\":{\"pid_kp\":1.0}}]}");
    ASSERT(config_load(path) == NULL,
           "impostor name=control on behavior lib + pid_kp must fail");
    /* 改名合法：my_control 跑 control 库写自己的键放行 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"my_control\","
        "\"library_path\":\"build/lib/libcontrol_node.so\","
        "\"params\":{\"pid_kp\":1.0}}]}");
    LauncherConfig* cfg = config_load(path);
    ASSERT(cfg != NULL, "renamed control instance + own key loads");
    config_free(cfg);
    /* 别名 actuator_pwm→actuator */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"my_act\","
        "\"library_path\":\"build/lib/libactuator_pwm_node.so\","
        "\"params\":{\"esc_channel\":1}}]}");
    cfg = config_load(path);
    ASSERT(cfg != NULL, "actuator_pwm alias + own key loads");
    config_free(cfg);
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"actuator\","
        "\"library_path\":\"build/lib/libactuator_pwm_node.so\","
        "\"params\":{\"pid_kp\":1.0}}]}");
    ASSERT(config_load(path) == NULL,
           "actuator alias + pid_kp must fail");
    /* Windows dll 形态 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"ctrl2\","
        "\"library_path\":\"build-win/lib/control_node.dll\","
        "\"params\":{\"cruise_speed\":1.0}}]}");
    ASSERT(config_load(path) == NULL,
           "dll identity control + cruise_speed must fail");
    unlink(path);
    PASS();
}

static void test_registry_r7_list_total(void) {
    TEST("registry R7: list returns total, params not capped at 64");
    TaskMeta one_task[1];
    int total_tasks = flow_registry_list_tasks(one_task, 1);
    ASSERT_EQ(total_tasks, flow_registry_task_count(),
              "list_tasks returns total");
    ASSERT(total_tasks > 1, "truncation detectable (total=%d > max=1)",
           total_tasks);
    TopicMeta one_topic[1];
    ASSERT_EQ(flow_registry_list_topics(one_topic, 1),
              flow_registry_topic_count(), "list_topics returns total");
    PluginMeta one_plugin[1];
    ASSERT_EQ(flow_registry_list_plugins(one_plugin, 1),
              flow_registry_plugin_count(), "list_plugins returns total");
    FlowSchemaEntry one_schema[1];
    ASSERT_EQ(flow_registry_list_schemas(one_schema, 1),
              flow_registry_schema_count(), "list_schemas returns total");
    /* params 越过旧 64 上限：list 与 export 都须全量对账 */
    char pname[32];
    for (int i = 0; param_count() <= 64 && i < 80; i++) {
        snprintf(pname, sizeof(pname), "r7.p%d", i);
        if (param_register_float(pname, 1.0, 0.0, 10.0, "r7") != 0) break;
    }
    ASSERT(param_count() > 64, "params exceed old 64 cap (%d)",
           param_count());
    FlowParamMeta few[4];
    ASSERT_EQ(flow_registry_list_params(few, 4), param_count(),
              "list_params returns total beyond 64");
    ParamEntry pent[2];
    ASSERT_EQ(param_list_all(pent, 2), param_count(),
              "param_list_all returns total");
    char* json = flow_registry_export_json();
    ASSERT(json != NULL, "export json");
    if (json) {
        /* 最后一个注册的参数名必须出现在 export 里（旧 64 截断丢尾） */
        ASSERT(strstr(json, "\"r7.p") != NULL, "export contains r7 params");
        char needle[64];
        snprintf(needle, sizeof(needle), "\"name\":\"%s\"", pname);
        ASSERT(strstr(json, needle) != NULL,
               "export contains last param %s (no 64 truncation)", pname);
        free(json);
    }
    PASS();
}


/* ── ⑤ R8：list 竞态/探总数 / 类型三账 / 身份 canonical ── */

static void* r8_register_params_thread(void* arg) {
    (void)arg;
    char pname[32];
    for (int i = 0; i < 40; i++) {
        snprintf(pname, sizeof(pname), "r8.conc%d", i);
        param_register_float(pname, 1.0, 0.0, 10.0, "r8");
        usleep(200);
    }
    return NULL;
}

static void test_registry_r8_list_probe_and_concurrent(void) {
    TEST("registry R8: NULL/0 probe + concurrent list_params");
    /* NULL/0 探总数与各 count 同账；非法入参负码，不冒充空表 */
    ASSERT_EQ(flow_registry_list_tasks(NULL, 0),
              flow_registry_task_count(), "list_tasks NULL/0 probe");
    ASSERT_EQ(flow_registry_list_topics(NULL, 0),
              flow_registry_topic_count(), "list_topics NULL/0 probe");
    ASSERT_EQ(flow_registry_list_plugins(NULL, 0),
              flow_registry_plugin_count(), "list_plugins NULL/0 probe");
    ASSERT_EQ(flow_registry_list_schemas(NULL, 0),
              flow_registry_schema_count(), "list_schemas NULL/0 probe");
    ASSERT_EQ(flow_registry_list_types(NULL, 0),
              flow_registry_type_count(), "list_types NULL/0 probe");
    ASSERT_EQ(flow_registry_list_params(NULL, 0), param_count(),
              "list_params NULL/0 probe");
    ASSERT_EQ(param_list_all(NULL, 0), param_count(),
              "param_list_all NULL/0 probe");
    ASSERT(flow_registry_list_tasks(NULL, 1) < 0,
           "list_tasks NULL/max>0 refused");
    TaskMeta one_task[1];
    ASSERT(flow_registry_list_tasks(one_task, -1) < 0,
           "list_tasks negative max refused");
    ASSERT(flow_registry_list_params(NULL, 1) < 0,
           "list_params NULL/max>0 refused");
    ASSERT(param_list_all(NULL, 1) < 0,
           "param_list_all NULL/max>0 refused");
    ASSERT_EQ(flow_registry_list_tasks(one_task, 0),
              flow_registry_task_count(), "list_tasks buf/0 probe");

    /* 并发注册增长 + list_params(max>当时总数)：R7 两次快照拼账
     * 在此形态堆越界（两席 ASAN 实锤）；单次快照下返回值恒
     * <=硬顶、写入条目恒有效。export summary 与数组同账。 */
    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, r8_register_params_thread, NULL),
              0, "spawn registrar");
    int bad = 0;
    FlowParamMeta* buf =
        (FlowParamMeta*)malloc(256 * sizeof(FlowParamMeta));
    if (!buf) bad = 1;
    for (int iter = 0; !bad && iter < 2000; iter++) {
        int total = flow_registry_list_params(buf, 256);
        if (total < 0 || total > PARAM_MAX_ENTRIES) { bad = 1; break; }
        int written = total < 256 ? total : 256;
        for (int i = 0; i < written; i++)
            if (!buf[i].name[0]) { bad = 1; break; }
        if (iter % 200 == 0) {
            char* json = flow_registry_export_json();
            if (!json) { bad = 1; break; }
            cJSON* root = cJSON_Parse(json);
            cJSON* summary = root ? cJSON_GetObjectItemCaseSensitive(
                                        root, "summary") : NULL;
            cJSON* params = root ? cJSON_GetObjectItemCaseSensitive(
                                       root, "params") : NULL;
            cJSON* sp = summary ? cJSON_GetObjectItemCaseSensitive(
                                      summary, "params") : NULL;
            if (!root || !cJSON_IsArray(params) || !cJSON_IsNumber(sp) ||
                (int)sp->valuedouble != cJSON_GetArraySize(params))
                bad = 1;
            if (root) cJSON_Delete(root);
            free(json);
        }
    }
    free(buf);
    pthread_join(th, NULL);
    ASSERT(!bad, "concurrent register + list_params/export consistent");
    ASSERT_EQ(flow_registry_list_params(NULL, 0), param_count(),
              "probe still agrees after concurrent growth");
    PASS();
}

static void test_registry_r8_type_accounts(void) {
    TEST("registry R8: type cache three accounts agree");
    int cached0 = flow_registry_list_types(NULL, 0);
    int dropped0 = flow_registry_type_dropped_count();
    ASSERT_EQ(flow_registry_type_count(), cached0,
              "type_count == list_types total before fill");
    /* 填满缓存再溢出 3 个不同类型；同一被丢弃类型重复通知
     * 5 次不得重复计数（R7 探针：三账 135/128/135）。 */
    int to_register = (cached0 < 128 ? 128 - cached0 : 0) + 3;
    TypeRegistryEntry last;
    memset(&last, 0, sizeof(last));
    for (int i = 0; i < to_register; i++) {
        TypeRegistryEntry e;
        memset(&e, 0, sizeof(e));
        snprintf(e.type_name, sizeof(e.type_name), "r8_type_%d", i);
        e.type_id = 0x5a000000u + (uint32_t)i;
        e.struct_size = 16;
        flow_registry_on_type_registered(&e);
        last = e;
    }
    for (int i = 0; i < 5; i++)
        flow_registry_on_type_registered(&last);
    ASSERT_EQ(flow_registry_list_types(NULL, 0), 128,
              "cache capped at 128");
    ASSERT_EQ(flow_registry_type_count(), 128,
              "type_count == cached (list) count");
    ASSERT_EQ(flow_registry_type_dropped_count(), dropped0 + 3,
              "distinct dropped counted once each");
    char* json = flow_registry_export_json();
    ASSERT(json != NULL, "export json");
    if (json) {
        cJSON* root = cJSON_Parse(json);
        cJSON* summary = root ? cJSON_GetObjectItemCaseSensitive(
                                    root, "summary") : NULL;
        cJSON* types = root ? cJSON_GetObjectItemCaseSensitive(
                                  root, "types") : NULL;
        cJSON* st = summary ? cJSON_GetObjectItemCaseSensitive(
                                  summary, "types") : NULL;
        cJSON* sd = summary ? cJSON_GetObjectItemCaseSensitive(
                                  summary, "types_dropped") : NULL;
        ASSERT(root && cJSON_IsArray(types) && cJSON_IsNumber(st) &&
               cJSON_IsNumber(sd), "summary types fields present");
        if (root && cJSON_IsArray(types) && cJSON_IsNumber(st) &&
            cJSON_IsNumber(sd)) {
            ASSERT_EQ((int)st->valuedouble, cJSON_GetArraySize(types),
                      "summary.types == types array length");
            ASSERT_EQ((int)sd->valuedouble,
                      flow_registry_type_dropped_count(),
                      "summary.types_dropped == dropped count");
        }
        if (root) cJSON_Delete(root);
        free(json);
    }
    /* 空身份拒绝（R8）：空 name/空列表条目不登记 */
    ASSERT_EQ(flow_registry_register_task("", "d", "liba.so",
                                          NULL, NULL, NULL),
              ERR_INVALID_PARAM, "empty task name refused");
    ASSERT_EQ(flow_registry_register_plugin("", "liba.so", NULL, NULL),
              ERR_INVALID_PARAM, "empty plugin name refused");
    const char* empty_entry[] = {"", NULL};
    ASSERT_EQ(flow_registry_register_task("r8_empty_input", "d",
                                          "liba.so", empty_entry,
                                          NULL, NULL),
              ERR_INVALID_PARAM, "empty input entry refused");
    ASSERT(flow_registry_get_task("r8_empty_input") == NULL,
           "empty-entry task not half-registered");
    PASS();
}

static void test_config_r8_identity_canonical(void) {
    TEST("config R8: library identity spelling canonicalized");
    char path[108];
    snprintf(path, sizeof(path), "/tmp/flow_cfg_r8_%ld.json", (long)getpid());
    /* 同一 behavior 库的拼写变体写 control 的 pid_kp 全须失败：
     * 大小写/尾随数字/dash/点分隔/尾斜杠/双 _node/全大写 */
    static const char* const bad_libs[] = {
        "build/lib/libBehavior_Planner_node.so",
        "build/lib/libbehavior_planner_node2.so",
        "build/lib/libbehavior-planner_node.so",
        "build/lib/libbehavior.planner_node.so",
        "build/lib/libbehavior_planner_node.so/",
        "build/lib/libbehavior_planner_node_node.so",
        "build/lib/LIBBEHAVIOR_PLANNER_NODE.SO",
        "build/lib/libbehavior_planner_node.so.1",
    };
    for (size_t i = 0; i < sizeof(bad_libs) / sizeof(bad_libs[0]); i++) {
        char json[512];
        snprintf(json, sizeof(json),
                 "{\"processes\":[{\"name\":\"my_behavior\","
                 "\"library_path\":\"%s\","
                 "\"params\":{\"pid_kp\":1.0}}]}", bad_libs[i]);
        write_temp_config(path, json);
        LauncherConfig* cfg = config_load(path);
        if (cfg) config_free(cfg);
        ASSERT(cfg == NULL, "variant %s + pid_kp must fail", bad_libs[i]);
    }
    /* 变体拼写写自己的键放行（canonical 不是一律拒绝） */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"my_behavior\","
        "\"library_path\":\"build/lib/libbehavior-planner_node.so\","
        "\"params\":{\"target_speed\":3.0}}]}");
    LauncherConfig* cfg = config_load(path);
    ASSERT(cfg != NULL, "dash variant + own key loads");
    config_free(cfg);
    /* control 变体：control2 身份写 pid_kp 放行、cruise_speed 失败 */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"my_ctrl\","
        "\"library_path\":\"build/lib/libcontrol2_node.so\","
        "\"params\":{\"cruise_speed\":1.0}}]}");
    ASSERT(config_load(path) == NULL,
           "control2 identity + cruise_speed must fail");
    /* 未知身份（自定义库+改名实例）带单归属键：WARN 放行不静默
     * （stderr 点名，合法新节点不误杀） */
    write_temp_config(path,
        "{\"processes\":[{\"name\":\"my_custom\","
        "\"library_path\":\"build/lib/libcustom.so\","
        "\"params\":{\"pid_kp\":1.0}}]}");
    cfg = config_load(path);
    ASSERT(cfg != NULL, "unknown identity + single-owner key loads (WARN)");
    config_free(cfg);
    unlink(path);
    PASS();
}

int main(void) {
    printf("\n\xE2\x95\x94\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x97\n");
    printf("\xE2\x95\x91  FlowEngine New Module Tests                    \xE2\x95\x91\n");
    printf("\xE2\x95\x9A\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x90\xE2\x95\x9D\n");

    /* ── Message Bus ────────────────────────── */
    printf("\n═══ L3-P2 Radar (L3 冗余：帧往返) ═══\n");
    test_radar_frame_roundtrip();

    printf("\n═══ Message Bus / Basic ═══\n");
    test_bus_pub_sub_basic();
    test_bus_pub_sub_multi();
    test_bus_wildcard_subscribe();
    test_bus_list_topics();
    test_bus_remap();
    test_bus_zero_copy_basic();
    test_bus_loaned_async();
    test_message_data_invalid_shm_ref();
    test_bus_subscribe_publish_race();
    test_bus_req_reply();
    test_bus_reject_invalid();
    test_bus_qos_drop_reports_error();
    test_bus_unsubscribe_waits_inflight();
    test_bus_zc_unsubscribe_waits();
    test_bus_service_lifecycle();
    test_bus_destroy_wakes_request();
    test_bus_sender_not_stale();
    test_bus_slot_reuse_cycles();
    test_bus_pending_accounting();
    test_bus_loan_commit_accounting();
    test_bus_qos_concurrent_reservation();
    test_bus_loan_commit_forged_ptr();
    test_bus_loan_commit_forged_size();
    test_bus_drop_oldest_hard_cap();
    test_bus_loan_abort_recycles();
    test_bus_loan_expired_commit_consumes();
    test_bus_topic_table_full_rejects();
    test_bus_topic_recycle_idle();
    test_bus_zero_copy_pin_across_callback();
    test_bus_qos_timing_concurrent_flip();
    test_bus_loan_hash_full_registry();
    test_bus_cb_oom_injection_accounting();
    test_bus_cb_oom_inject_env_contract();
    test_bus_cross_callback_unsubscribe_waits();
    test_bus_unsubscribe_pending_snapshot_entry();
    test_bus_slot_generation_isolation();
    test_bus_tls_deep_nesting_destroy();
    test_bus_request_remap_and_reply_sender();

    /* ── Task Manager ───────────────────────── */
    printf("\n═══ Task Manager ═══\n");
    test_tmgr_create_destroy();
    test_tmgr_register();
    test_tmgr_list_tasks();
    test_tmgr_health_check();
    test_tmgr_dependency();

    /* ── IPC Channel ────────────────────────── */
    printf("\n═══ IPC Channel ═══\n");
    test_ipc_open_close();
    test_ipc_pub_sub();

    /* ── Discovery ──────────────────────────── */
    printf("\n═══ Discovery ═══\n");
    test_disc_create_destroy();
    test_disc_advertise_topic();
    test_disc_topology();
    test_disc_multicast_port_wire();

    /* ── Bag ────────────────────────────────── */
    printf("\n═══ Bag ═══\n");
    test_bag_write_read();
    test_bag_filtered_play();
    test_bag_async_flush();
    test_bag_attach_detach();
    test_bag_empty_close();

    /* ── FlowRegistry ───────────────────────── */
    printf("\n═══ FlowRegistry ═══\n");
    test_freg_register_task();
    test_freg_list_tasks();
    test_freg_topic();
    test_freg_schema();
    test_freg_list_schemas();
    test_freg_plugin();
    test_freg_json_export();
    test_freg_total_count();
    test_freg_list_types();

    /* ── Param Registry ─────────────────────── */
    printf("\n═══ Param Registry ═══\n");
    test_param_int_range();
    test_param_float_range();
    test_param_not_found();
    test_param_registry_bridge();
    test_param_contract_hot_callback();
    test_param_contract_conflicts();
    test_param_contract_try_get_and_set();
    test_param_bridge_contract();
    test_param_r2_hot_lifecycle();
    test_param_r2_bridge_framing();
    test_config_strict();
    test_config_r2_strict();
    test_param_r3_callback_unregister_waits();
    test_param_r3_abi_handshake();
    test_param_r3_hot_refcount();
    test_config_r3_params_keys();
    test_param_r3_bridge_concurrent();
    test_config_r4_params_key_variants();
    test_param_r4_nested_ancestor_unregister();
    test_param_r4_register_hot_idempotent();
    test_config_r5_nested_params_keys();
    test_param_r5_get_entry_snapshot();
    test_config_r5_known_keys_drift_gate();
    test_config_r6_node_key_binding();
    test_param_r6_hot_owner();
    test_flow_registry_r6_conflicts();
    test_auto_tuner_r6_contract();
    test_registry_r7_reject_then_usable();
    test_config_r7_library_identity();
    test_registry_r7_list_total();
    test_registry_r8_list_probe_and_concurrent();
    test_registry_r8_type_accounts();
    test_config_r8_identity_canonical();

    /* ── Summary ────────────────────────────── */
    printf("\n╔════════════════════════════════╗\n");
    printf("║  Tests: %3d passed, %3d failed  ║\n", g_passed, g_failed);
    printf("╚════════════════════════════════╝\n");

    return g_failed > 0 ? 1 : 0;
}