/**
 * test_modules.c — FlowEngine 模块单元测试
 *
 * 覆盖: serializer, state_machine, scheduler, fusion,
 *       clock_service, scenario_loader
 *
 * 编译: gcc -I include -I build/gen tests/test_modules.c src/core/serializer.c
 *        src/core/state_machine.c src/core/scheduler.c src/core/fusion.c
 *        src/core/message_bus.c src/core/clock_service.c
 *        src/core/scenario_loader.c ... -lpthread -lrt -lm -lcjson
 *
 * 运行: ./build/bin/test_modules
 */

#include "serializer.h"
#include "state_machine.h"
#include "scheduler.h"
#include "fusion.h"
#include "message_bus.h"
#include "error_codes.h"
#include "adas_msgs_gen.h"
#include "clock_service.h"
#include "scenario_loader.h"
#include <cjson/cJSON.h>
#include "nmea_parser.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <pthread.h>
#ifndef _WIN32
#include <dirent.h>
#endif

static int g_passed = 0;
static int g_failed = 0;

#define TEST(name)  printf("  %-50s ", name)
#define PASS()      do { printf("✅ PASS\n"); g_passed++; } while(0)
#define FAIL(...) do { printf("❌ FAIL: "); printf(__VA_ARGS__); printf("\n"); g_failed++; } while(0)
#define ASSERT(cond, ...) if (!(cond)) { FAIL(__VA_ARGS__); return; }
#define ASSERT_EQ(a, b, ...) if ((a) != (b)) { \
        printf("❌ FAIL: "); \
        printf(__VA_ARGS__); \
        printf(" (got %d, expected %d)\n", (int)(a), (int)(b)); \
        g_failed++; \
        return; \
    }

/* ══════════════════════════════════════════════════════════ */
/* Serializer Tests                                          */
/* ══════════════════════════════════════════════════════════ */

static void test_fnv1a_hash(void) {
    TEST("fnv1a_hash empty string");
    uint32_t h = fnv1a_hash((const uint8_t*)"", 0);
    ASSERT(h == FNV1A_INIT, "empty hash should be FNV1A_INIT");

    TEST("fnv1a_hash known value");
    h = fnv1a_hash((const uint8_t*)"hello", 5);
    ASSERT(h != FNV1A_INIT, "hash should differ from init");
    /* FNV-1a("hello") = 0x4f9f2cab */
    ASSERT(h == 0x4f9f2cab, "FNV-1a('hello') mismatch");

    TEST("fnv1a_hash deterministic");
    uint32_t h2 = fnv1a_hash((const uint8_t*)"hello", 5);
    ASSERT(h == h2, "hash should be deterministic");

    PASS();
}

static void test_type_registry(void) {
    TEST("type registry empty");
    ASSERT(serializer_type_count() >= 0, "count should be non-negative");

    TEST("type registry register");
    TypeRegistryEntry e = {
        .type_id = 0xDEADBEEF, .schema_version = 1, .struct_size = 42,
        .type_name = "TestType", .serialize = NULL, .deserialize = NULL, .endian_swap = NULL,
        .schema_hash = 0, .fields = NULL, .field_count = 0
    };
    ASSERT_EQ(serializer_register_type(&e), 0, "register failed");

    TEST("type registry lookup");
    const TypeRegistryEntry* found = serializer_lookup_type(0xDEADBEEF);
    ASSERT(found != NULL, "lookup should find registered type");
    ASSERT(strcmp(found->type_name, "TestType") == 0, "type name mismatch");

    TEST("type registry lookup not found");
    found = serializer_lookup_type(0xCAFEBABE);
    ASSERT(found == NULL, "lookup should return NULL for unknown type");

    PASS();
}

/* 字段级 schema：验证 codegen 生成的字段元信息与 schema hash */
static void test_schema_metadata(void) {
    LidarFrame_register_type();

    TEST("schema hash generated (non-zero)");
    ASSERT(LIDARFRAME_SCHEMA_HASH != 0, "schema hash should be non-zero");

    TEST("registry carries field metadata");
    const TypeRegistryEntry* e = serializer_lookup_by_name("LidarFrame");
    ASSERT(e != NULL, "LidarFrame should be registered");
    ASSERT(e->schema_hash == LIDARFRAME_SCHEMA_HASH, "schema_hash mismatch");
    ASSERT_EQ(e->field_count, 6, "LidarFrame should have 6 fields");
    ASSERT(e->fields != NULL, "fields table should be present");

    TEST("field descriptor content");
    ASSERT(strcmp(e->fields[0].name, "x") == 0, "field[0] name should be x");
    ASSERT(e->fields[0].kind == FIELD_KIND_FLOAT, "field[0] should be float");
    ASSERT(e->fields[4].kind == FIELD_KIND_UINT, "point_count should be uint");
    ASSERT(e->fields[0].array_len == 1, "scalar field array_len should be 1");

    TEST("nested/array field metadata (ObstacleList)");
    ObstacleList_register_type();
    const TypeRegistryEntry* ol = serializer_lookup_by_name("ObstacleList");
    ASSERT(ol != NULL, "ObstacleList should be registered");
    /* obstacles[128] is a nested array field (容量 64→128 扩容后) */
    bool found_nested_array = false;
    for (uint16_t i = 0; i < ol->field_count; i++) {
        if (ol->fields[i].kind == FIELD_KIND_NESTED && ol->fields[i].array_len == 128) {
            found_nested_array = true;
        }
    }
    ASSERT(found_nested_array, "should find nested array field obstacles[128]");

    PASS();
}

/* 跨版本兼容性策略判定 */
static void test_schema_compat(void) {
    /* 注册一个已知 hash/version 的基准类型 */
    static const FieldDesc dummy_fields[] = {
        { "a", FIELD_KIND_UINT, 0, 4, 1 },
    };
    TypeRegistryEntry base = {
        .type_id = 0x11112222, .schema_version = 2, .struct_size = 4,
        .type_name = "CompatType", .serialize = NULL, .deserialize = NULL, .endian_swap = NULL,
        .schema_hash = 0xAABBCCDD, .fields = dummy_fields, .field_count = 1,
    };
    ASSERT_EQ(serializer_register_type(&base), 0, "register base failed");

    TEST("compat: unknown type");
    ASSERT_EQ(serializer_check_compat("NoSuchType", 1, 0x1234), SCHEMA_UNKNOWN,
              "unregistered type should be UNKNOWN");

    TEST("compat: identical hash");
    ASSERT_EQ(serializer_check_compat("CompatType", 2, 0xAABBCCDD), SCHEMA_IDENTICAL,
              "same hash should be IDENTICAL");

    TEST("compat: evolved (diff version + diff hash)");
    ASSERT_EQ(serializer_check_compat("CompatType", 3, 0x99887766), SCHEMA_COMPATIBLE,
              "diff version+hash should be COMPATIBLE");

    TEST("compat: breaking (same version + diff hash)");
    ASSERT_EQ(serializer_check_compat("CompatType", 2, 0x99887766), SCHEMA_INCOMPATIBLE,
              "same version diff hash should be INCOMPATIBLE");

    TEST("compat: missing hash falls back to version");
    ASSERT_EQ(serializer_check_compat("CompatType", 2, 0), SCHEMA_IDENTICAL,
              "no hash + same version should be IDENTICAL");
    ASSERT_EQ(serializer_check_compat("CompatType", 5, 0), SCHEMA_COMPATIBLE,
              "no hash + diff version should be COMPATIBLE");

    PASS();
}

/* A-F4: message_bus_publish_typed 必须按 type_name 从 TypeRegistry 自动填
 * type_id + schema_hash + schema_version 三字段。订阅端按这三字段做 compat 判别
 * 的依据。type_name=NULL 时退化（字段全 0），与旧 publish 行为一致。 */
static Message g_typed_captured_msg;
static volatile int g_typed_captured = 0;
static void on_typed_capture(const Message* msg, void* user_data) {
    (void)user_data;
    g_typed_captured_msg = *msg;
    g_typed_captured = 1;
}

static void test_publish_typed_schema_metadata(void) {
    TEST("publish_typed fills type_id+schema_hash+version from registry");
    MessageBus* bus = message_bus_create(NULL);
    ASSERT(bus != NULL, "bus create");

    g_typed_captured = 0;
    memset(&g_typed_captured_msg, 0, sizeof(g_typed_captured_msg));
    message_bus_subscribe(bus, "test/typed", on_typed_capture, NULL);

    const char payload[] = "hello typed";
    int rc = message_bus_publish_typed(bus, "test/typed", "tester", "CompatType",
                                        payload, sizeof(payload));
    ASSERT_EQ(rc, 0, "publish_typed rc");

    /* 触发分发：阻塞等待 callback。 */
    for (int i = 0; i < 1000 && !g_typed_captured; ++i) {
        usleep(1000);  /* 1ms */
    }
    ASSERT(g_typed_captured, "callback not fired");

    /* type_id/schema_hash/schema_version 必须按 CompatType 注册表填上 */
    ASSERT(g_typed_captured_msg.type_id == 0x11112222u,
           "type_id should match CompatType registry (got 0x%08x)", g_typed_captured_msg.type_id);
    ASSERT(g_typed_captured_msg.schema_hash == 0xAABBCCDDu,
           "schema_hash should match registry (got 0x%08x)", g_typed_captured_msg.schema_hash);
    ASSERT(g_typed_captured_msg.schema_version == 2,
           "schema_version should match registry (got %u)", g_typed_captured_msg.schema_version);

    message_bus_destroy(bus);
    PASS();
}

static void test_serialize_roundtrip(void) {
    TEST("serialize/deserialize roundtrip");
    /* Simple struct for testing */
    typedef struct {
        float x, y, z;
        uint32_t seq;
    } TestPoint;

    TestPoint orig = { .x = 1.0f, .y = 2.0f, .z = 3.0f, .seq = 42 };
    uint8_t buf[256];
    size_t sz = sizeof(orig);

    /* Simulate serialize */
    memcpy(buf, &orig, sz);

    /* Simulate deserialize */
    TestPoint restored;
    memcpy(&restored, buf, sz);

    ASSERT(fabsf(restored.x - orig.x) < 0.001f, "x mismatch");
    ASSERT(fabsf(restored.y - orig.y) < 0.001f, "y mismatch");
    ASSERT(restored.seq == orig.seq, "seq mismatch");

    PASS();
}

/* 用生成的 _serialize/_deserialize 验证：往返无损 + 线格式恒为小端（跨主机） */
static void test_gen_serialize_roundtrip(void) {
    TEST("generated GpsData serialize/deserialize roundtrip");
    GpsData orig = {
        .latitude     = 37.7749,
        .longitude    = -122.4194,
        .speed_mps    = 12.5f,
        .heading_deg  = 88.25f,
        .accuracy_m   = 1.5f,
        .timestamp_us = 0x0102030405060708ULL,  /* 每字节唯一，便于校验字节序 */
    };

    uint8_t buf[256];
    size_t sz = 0;
    ASSERT(GpsData_serialize(&orig, buf, &sz) == 0, "serialize failed");
    ASSERT(sz > 0 && sz <= sizeof(buf), "bad serialized size");

    GpsData restored;
    ASSERT(GpsData_deserialize(&restored, buf, sz) == 0, "deserialize failed");

    ASSERT(fabs(restored.latitude  - orig.latitude)  < 1e-9, "latitude mismatch");
    ASSERT(fabs(restored.longitude - orig.longitude) < 1e-9, "longitude mismatch");
    ASSERT(fabsf(restored.speed_mps   - orig.speed_mps)   < 1e-6f, "speed mismatch");
    ASSERT(fabsf(restored.heading_deg - orig.heading_deg) < 1e-6f, "heading mismatch");
    ASSERT(restored.timestamp_us == orig.timestamp_us, "timestamp mismatch");

    /* 线格式规范 = 小端：timestamp_us 对齐到自然偏移，LSB 必在低地址。
     * 这个断言在小端与大端主机上都必须成立（大端主机序列化时已交换）。 */
    size_t ts_off = offsetof(GpsData, timestamp_us);
    ASSERT(buf[ts_off] == 0x08, "wire not little-endian (LSB)");
    ASSERT(buf[ts_off + 7] == 0x01, "wire not little-endian (MSB)");

    PASS();
}

static void test_msg_cast(void) {
    TEST("msg_cast with matching size");
    Message msg;
    memset(&msg, 0, sizeof(msg));
    msg.data_size = 12;
    const void* p = _msg_cast_impl(&msg, 0, 12, "TestType");
    ASSERT(p == msg.data, "should return data ptr");

    TEST("msg_cast with mismatched size");
    p = _msg_cast_impl(&msg, 0, 24, "TestType");
    ASSERT(p == NULL, "should return NULL on size mismatch");

    PASS();
}

static void test_endian_detection(void) {
    TEST("endian detection");
    bool is_be = serializer_is_big_endian();
    uint8_t marker = serializer_endian_marker();
    ASSERT(marker == (is_be ? ENDIAN_MARKER_BE : ENDIAN_MARKER_LE),
           "endian marker mismatch");

    TEST("endian swap32 symmetry");
    uint32_t val = 0x12345678;
    uint8_t* bytes = (uint8_t*)&val;
    serializer_swap32(bytes);
    serializer_swap32(bytes);
    ASSERT(*(uint32_t*)bytes == 0x12345678, "swap32 should be symmetric");

    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* State Machine Tests                                       */
/* ══════════════════════════════════════════════════════════ */

static void test_sm_lifecycle(void) {
    TEST("sm init");
    ReflectiveStateMachine sm;
    statem_init(&sm, SM_TABLE_STANDARD, SM_STATE_INITIALIZED, "test");
    ASSERT(statem_current(&sm) == SM_STATE_INITIALIZED, "initial state wrong");

    TEST("sm START -> RUNNING");
    ASSERT(statem_send_event(&sm, SM_EVENT_START, NULL), "START should succeed");
    ASSERT(statem_current(&sm) == SM_STATE_RUNNING, "should be RUNNING");

    TEST("sm STOP -> STOPPING");
    ASSERT(statem_send_event(&sm, SM_EVENT_STOP, NULL), "STOP should succeed");
    ASSERT(statem_current(&sm) == SM_STATE_STOPPING, "should be STOPPING");

    TEST("sm DONE -> STOPPED");
    ASSERT(statem_send_event(&sm, SM_EVENT_DONE, NULL), "DONE should succeed");
    ASSERT(statem_current(&sm) == SM_STATE_STOPPED, "should be STOPPED");

    PASS();
}

static void test_sm_illegal_transition(void) {
    TEST("sm illegal: INITIALIZED + STOP rejected");
    ReflectiveStateMachine sm;
    statem_init(&sm, SM_TABLE_STANDARD, SM_STATE_INITIALIZED, "test");
    bool ok = statem_send_event(&sm, SM_EVENT_STOP, NULL);
    ASSERT(!ok, "illegal transition should be rejected");
    ASSERT(statem_current(&sm) == SM_STATE_INITIALIZED, "state should not change");

    PASS();
}

static void test_sm_new_transitions(void) {
    TEST("sm RUNNING + DONE -> STOPPED (自行结束)");
    ReflectiveStateMachine sm;
    statem_init(&sm, SM_TABLE_STANDARD, SM_STATE_INITIALIZED, "test");
    ASSERT(statem_send_event(&sm, SM_EVENT_START, NULL), "START should succeed");
    ASSERT(statem_send_event(&sm, SM_EVENT_DONE, NULL), "RUNNING + DONE should succeed");
    ASSERT(statem_current(&sm) == SM_STATE_STOPPED, "should be STOPPED");

    TEST("sm INITIALIZED + ERROR -> ERROR (init 失败)");
    ReflectiveStateMachine sm2;
    statem_init(&sm2, SM_TABLE_STANDARD, SM_STATE_INITIALIZED, "test");
    ASSERT(statem_send_event(&sm2, SM_EVENT_ERROR, NULL), "INITIALIZED + ERROR should succeed");
    ASSERT(statem_current(&sm2) == SM_STATE_ERROR, "should be ERROR");

    PASS();
}

static void test_sm_illegal_policy(void) {
    TEST("sm send_event_ex 统一错误码");
    ReflectiveStateMachine sm;
    statem_init(&sm, SM_TABLE_STANDARD, SM_STATE_INITIALIZED, "test");
    ASSERT_EQ(statem_send_event_ex(&sm, SM_EVENT_START, NULL), ERR_OK,
              "合法转移应返回 ERR_OK");
    ASSERT_EQ(statem_send_event_ex(&sm, SM_EVENT_RESUME, NULL), ERR_ILLEGAL_TRANSITION,
              "非法转移应返回 ERR_ILLEGAL_TRANSITION");
    ASSERT(statem_current(&sm) == SM_STATE_RUNNING, "WARN 策略下状态不变");

    TEST("sm illegal policy REJECT 保持状态不变");
    ReflectiveStateMachine sm2;
    statem_init(&sm2, SM_TABLE_STANDARD, SM_STATE_INITIALIZED, "test");
    statem_set_illegal_policy(&sm2, SM_ILLEGAL_REJECT);
    ASSERT_EQ(statem_send_event_ex(&sm2, SM_EVENT_STOP, NULL), ERR_ILLEGAL_TRANSITION,
              "REJECT 策略仍返回 ERR_ILLEGAL_TRANSITION");
    ASSERT(statem_current(&sm2) == SM_STATE_INITIALIZED, "REJECT 策略下状态不变");

    TEST("sm illegal policy GOTO_ERROR 进入 ERROR 态");
    ReflectiveStateMachine sm3;
    statem_init(&sm3, SM_TABLE_STANDARD, SM_STATE_INITIALIZED, "test");
    statem_set_illegal_policy(&sm3, SM_ILLEGAL_GOTO_ERROR);
    ASSERT_EQ(statem_send_event_ex(&sm3, SM_EVENT_STOP, NULL), ERR_ILLEGAL_TRANSITION,
              "GOTO_ERROR 策略返回 ERR_ILLEGAL_TRANSITION");
    ASSERT(statem_current(&sm3) == SM_STATE_ERROR, "GOTO_ERROR 策略应进入 ERROR 态");

    PASS();
}

static void test_sm_guard(void) {
    TEST("sm guard rejects transition");
    ReflectiveStateMachine sm;
    statem_init(&sm, SM_TABLE_STANDARD, SM_STATE_INITIALIZED, "test");

    /* Install guard that rejects STOP when seq < 5 */
    static int seq = 0;
    sm.guard = [](void*, StateId from, EventId ev, StateId to) -> bool {
        (void)from; (void)to;
        if (ev == SM_EVENT_STOP) {
            seq++;
            return seq >= 5;  /* Only allow after 5 attempts */
        }
        return true;
    };

    /* START first */
    ASSERT(statem_send_event(&sm, SM_EVENT_START, NULL), "START should succeed");

    /* STOP should be rejected 4 times */
    for (int i = 0; i < 4; i++) {
        ASSERT(!statem_send_event(&sm, SM_EVENT_STOP, NULL),
               "STOP should be rejected by guard (#%d)", i+1);
    }
    /* 5th time should succeed */
    ASSERT(statem_send_event(&sm, SM_EVENT_STOP, NULL), "STOP should succeed after guard passes");
    ASSERT(statem_current(&sm) == SM_STATE_STOPPING, "should be STOPPING");

    PASS();
}

static void test_sm_reflection(void) {
    TEST("sm allowed events");
    ReflectiveStateMachine sm;
    statem_init(&sm, SM_TABLE_STANDARD, SM_STATE_RUNNING, "test");
    ASSERT(statem_can_transition(&sm, SM_EVENT_STOP), "RUNNING should allow STOP");
    ASSERT(statem_can_transition(&sm, SM_EVENT_PAUSE), "RUNNING should allow PAUSE");
    ASSERT(!statem_can_transition(&sm, SM_EVENT_RESUME), "RUNNING should NOT allow RESUME");

    TEST("sm allowed_events list");
    EventId allowed[8];
    int n = statem_allowed_events(&sm, allowed, 8);
    ASSERT(n >= 2, "should have at least 2 allowed events");

    bool has_stop = false, has_pause = false;
    for (int i = 0; i < n; i++) {
        if (allowed[i] == SM_EVENT_STOP) has_stop = true;
        if (allowed[i] == SM_EVENT_PAUSE) has_pause = true;
    }
    ASSERT(has_stop && has_pause, "STOP and PAUSE should be in allowed events");

    PASS();
}

static void test_sm_dynamic_rules(void) {
    TEST("sm add dynamic transition");
    ReflectiveStateMachine sm;
    statem_init(&sm, SM_TABLE_STANDARD, SM_STATE_RUNNING, "test");
    ASSERT(statem_add_transition(&sm, SM_STATE_RUNNING, 99, SM_STATE_PAUSED, "custom") == 0,
           "add transition failed");

    TEST("sm dynamic transition works");
    ASSERT(statem_can_transition(&sm, 99), "custom event should now be allowed");
    ASSERT(statem_send_event(&sm, 99, NULL), "custom transition should succeed");
    ASSERT(statem_current(&sm) == SM_STATE_PAUSED, "should be PAUSED");

    statem_cleanup(&sm);
    PASS();
}

static void test_sm_guard_runtime_swap(void) {
    TEST("sm guard runtime set/clear");
    ReflectiveStateMachine sm;
    statem_init(&sm, SM_TABLE_STANDARD, SM_STATE_INITIALIZED, "test");
    statem_send_event(&sm, SM_EVENT_START, NULL);

    /* Install blocking guard */
    sm.guard = [](void*, StateId, EventId, StateId) -> bool { return false; };
    ASSERT(!statem_send_event(&sm, SM_EVENT_STOP, NULL), "guard should block STOP");

    /* Remove guard */
    statem_set_guard(&sm, NULL);
    ASSERT(statem_get_guard(&sm) == NULL, "guard should be NULL after removal");
    ASSERT(statem_send_event(&sm, SM_EVENT_STOP, NULL), "STOP should work after guard removed");

    PASS();
}

/* ── 驾驶模式状态机 (NA/ACC/CP/NP/NOA) ─────────────────────── */
/* 模拟 planning_node.c 里真实使用的 guard 风格：升级需要满足条件，
 * 否则静默拒绝（不改变状态）——这是 NOA 与 LCC 的关键区别所在。 */
struct ModeConds {
    bool sensors_online;
    bool highway;
    bool route_loaded;
};

static bool mode_guard_for_test(void* task, StateId /*from*/, EventId event, StateId to) {
    ModeConds* c = static_cast<ModeConds*>(task);
    StateId to_mode = SM_MODE_OF(to);
    if (event == SM_EVT_CONDITIONS_MET) return c->sensors_online;
    if (event == SM_EVT_MODE_UPGRADE) {
        if (to_mode == SM_MODE_CP)  return c->sensors_online;
        if (to_mode == SM_MODE_NP)  return c->highway;
        if (to_mode == SM_MODE_NOA) return c->route_loaded;
    }
    return true;
}

static void test_sm_mode_switching_upgrade_chain(void) {
    TEST("mode sm NA->ACC->CP->NP->NOA full upgrade with all conditions met");
    ReflectiveStateMachine sm;
    ModeConds conds = { true, true, true };
    statem_init(&sm, SM_TABLE_MODE_SWITCHING, SM_MODE_NA, "mode");
    statem_set_guard(&sm, mode_guard_for_test);

    ASSERT(statem_send_event(&sm, SM_EVT_CONDITIONS_MET, &conds), "NA->ACC should succeed");
    ASSERT(SM_MODE_OF(statem_current(&sm)) == SM_MODE_ACC, "should be in ACC");
    ASSERT(statem_send_event(&sm, SM_EVT_MODE_UPGRADE, &conds), "ACC->CP should succeed");
    ASSERT(SM_MODE_OF(statem_current(&sm)) == SM_MODE_CP, "should be in CP");
    ASSERT(statem_send_event(&sm, SM_EVT_MODE_UPGRADE, &conds), "CP->NP should succeed");
    ASSERT(SM_MODE_OF(statem_current(&sm)) == SM_MODE_NP, "should be in NP");
    ASSERT(statem_send_event(&sm, SM_EVT_MODE_UPGRADE, &conds), "NP->NOA should succeed");
    ASSERT(SM_MODE_OF(statem_current(&sm)) == SM_MODE_NOA, "should be in NOA");

    PASS();
}

static void test_sm_mode_switching_guard_blocks_noa_without_route(void) {
    TEST("mode sm guard rejects NP->NOA without route loaded");
    ReflectiveStateMachine sm;
    ModeConds conds = { true, true, false };  /* no route -> HD map/nav unavailable */
    statem_init(&sm, SM_TABLE_MODE_SWITCHING, SM_MODE_NA, "mode");
    statem_set_guard(&sm, mode_guard_for_test);

    statem_send_event(&sm, SM_EVT_CONDITIONS_MET, &conds);
    statem_send_event(&sm, SM_EVT_MODE_UPGRADE, &conds);  /* -> CP */
    statem_send_event(&sm, SM_EVT_MODE_UPGRADE, &conds);  /* -> NP */
    ASSERT(SM_MODE_OF(statem_current(&sm)) == SM_MODE_NP, "should be stuck at NP");

    ASSERT(!statem_send_event(&sm, SM_EVT_MODE_UPGRADE, &conds),
           "NP->NOA should be rejected without route");
    ASSERT(SM_MODE_OF(statem_current(&sm)) == SM_MODE_NP,
           "mode should remain NP after guard rejection");

    /* route becomes available -> upgrade now succeeds */
    conds.route_loaded = true;
    ASSERT(statem_send_event(&sm, SM_EVT_MODE_UPGRADE, &conds),
           "NP->NOA should succeed once route is loaded");
    ASSERT(SM_MODE_OF(statem_current(&sm)) == SM_MODE_NOA, "should now be in NOA");

    PASS();
}

static void test_sm_mode_switching_downgrade_on_conditions_lost(void) {
    TEST("mode sm downgrades to NA on CONDITIONS_LOST from any mode");
    ReflectiveStateMachine sm;
    ModeConds conds = { true, true, true };
    statem_init(&sm, SM_TABLE_MODE_SWITCHING, SM_MODE_NA, "mode");
    statem_set_guard(&sm, mode_guard_for_test);

    statem_send_event(&sm, SM_EVT_CONDITIONS_MET, &conds);
    statem_send_event(&sm, SM_EVT_MODE_UPGRADE, &conds);  /* -> CP */
    statem_send_event(&sm, SM_EVT_MODE_UPGRADE, &conds);  /* -> NP */
    statem_send_event(&sm, SM_EVT_MODE_UPGRADE, &conds);  /* -> NOA */
    ASSERT(SM_MODE_OF(statem_current(&sm)) == SM_MODE_NOA, "precondition: should be in NOA");

    ASSERT(statem_send_event(&sm, SM_EVT_CONDITIONS_LOST, &conds),
           "NOA + CONDITIONS_LOST should transition");
    ASSERT(SM_MODE_OF(statem_current(&sm)) == SM_MODE_NA,
           "should safely fall back to NA (ODD boundary lost)");

    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Scheduler Tests                                           */
/* ══════════════════════════════════════════════════════════ */

static void test_rate_control(void) {
    TEST("rate_control unlimited");
    RateControl rc;
    rate_control_init(&rc, 0.0);
    ASSERT(rate_control_acquire(&rc), "unlimited should always allow");

    TEST("rate_control limited 10Hz");
    rate_control_init(&rc, 10.0);
    ASSERT(rate_control_acquire(&rc), "first acquire should succeed");
    ASSERT(!rate_control_acquire(&rc), "second acquire too soon");
    usleep(150000); /* wait >100ms */
    ASSERT(rate_control_acquire(&rc), "acquire after wait should succeed");

    PASS();
}

static void test_latency_tracker(void) {
    TEST("latency_tracker single sample");
    LatencyTracker lt;
    memset(&lt, 0, sizeof(lt));
    latency_tracker_record(&lt, 100);
    LatencyStats s = latency_tracker_stats(&lt);
    ASSERT(s.min_us == 100 && s.max_us == 100, "min/max should equal single sample");

    TEST("latency_tracker P50/P99");
    for (int i = 0; i < 100; i++) {
        latency_tracker_record(&lt, (uint64_t)(i * 10));  /* 0, 10, 20, ... 990 */
    }
    s = latency_tracker_stats(&lt);
    ASSERT(s.sample_count == 101, "sample count wrong");
    ASSERT(s.p50_us >= 475 && s.p50_us <= 525, "P50 should be ~500us");
    ASSERT(s.p99_us >= 960, "P99 should be >= 960us");

    PASS();
}

static void test_scheduler_register(void) {
    TEST("scheduler create and register");
    Scheduler* sched = scheduler_create(NULL);
    ASSERT(sched != NULL, "create failed");

    TaskBase task;
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, 64, "test_task");
    task_base_init(&task, NULL, &cfg);

    int tid = scheduler_register_task(sched, &task, "test_task");
    ASSERT(tid >= 0, "register failed");
    ASSERT(scheduler_task_count(sched) == 1, "count should be 1");

    ASSERT(scheduler_start(sched) == 0, "start failed");
    scheduler_stop(sched);
    scheduler_destroy(sched);

    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Fusion Tests                                              */
/* ══════════════════════════════════════════════════════════ */

static void test_message_buffer(void) {
    TEST("message_buffer create");
    MessageBuffer* mb = message_buffer_create("test/topic", 0x1234, 16, 5000000);
    ASSERT(mb != NULL, "create failed");

    TEST("message_buffer push and find_nearest");
    Message msg;
    memset(&msg, 0, sizeof(msg));
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;

    /* Use current-time timestamps so window check passes */
    uint64_t t1 = now - 1000;  /* 1ms ago */
    uint64_t t2 = now - 500;   /* 0.5ms ago */

    msg.timestamp_us = t1;
    snprintf(msg.topic, 64, "test/topic");
    msg.data_size = 8;
    message_buffer_push(mb, &msg);

    msg.timestamp_us = t2;
    message_buffer_push(mb, &msg);

    uint64_t target = now - 750;
    const Message* found = message_buffer_find_nearest(mb, target, 1000000);
    ASSERT(found != NULL, "should find nearest message");
    /* Closest to target should be t2 (delta smaller) */
    ASSERT(found->timestamp_us == t1 || found->timestamp_us == t2,
           "should find a message within range");

    TEST("message_buffer find outside narrow window");
    found = message_buffer_find_nearest(mb, now - 2000, 10);  /* max_delta=10us, target far */
    ASSERT(found == NULL, "should return NULL outside max delta");

    TEST("message_buffer latest");
    found = message_buffer_latest(mb);
    ASSERT(found != NULL, "should have latest message");
    ASSERT(found->timestamp_us == t2, "latest timestamp wrong");

    message_buffer_destroy(mb);
    PASS();
}

static void test_fusion_node(void) {
    TEST("fusion_node create");
    FusionPolicy policy = FUSION_POLICY_TIME_ALIGNED;
    MessageBus* bus = message_bus_create("test_fusion_bus");
    FusionNode* fn = fusion_node_create("test_fusion", bus, &policy);
    ASSERT(fn != NULL, "create failed");

    TEST("fusion_node add inputs");
    ASSERT(fusion_node_add_input(fn, "sensor/a", 0xAAAA, 16) == 0, "add input a failed");
    ASSERT(fusion_node_add_input(fn, "sensor/b", 0xBBBB, 16) == 0, "add input b failed");

    TEST("fusion_node set output");
    ASSERT(fusion_node_set_output(fn, "fusion/out", 0xCCCC) == 0, "set output failed");

    fusion_node_destroy(fn);
    message_bus_destroy(bus);
    PASS();
}

static void test_message_buffer_sim_clock(void) {
    TEST("message_buffer sim_mode monotonic wall align");
    MessageBuffer* mb = message_buffer_create("test/sim_wall", 0x1234, 16, 5000000);
    ASSERT(mb != NULL, "create failed");

    /* Sim clock frozen at 0 (or running behind wall uptime) must NOT cause
     * message_buffer_push eviction or message_buffer_find_nearest miss on
     * messages stamped with clock_now_monotonic_wall_us(). */
    clock_set_sim_mode(true);
    clock_set_sim_time(0);

    uint64_t wall_now = clock_now_monotonic_wall_us();
    uint32_t payload = 42;
    Message msg;
    memset(&msg, 0, sizeof(msg));
    snprintf(msg.topic, sizeof(msg.topic), "test/sim_wall");
    msg.type = MSG_TYPE_PUBLISH;
    msg.type_id = 0x1234;
    msg.timestamp_us = wall_now - 5000;
    msg.data_size = sizeof(payload);
    memcpy(msg.data, &payload, sizeof(payload));
    ASSERT(message_buffer_push(mb, &msg) == 0, "push failed");

    const Message* found = message_buffer_find_nearest(mb, wall_now - 4000, 120000);
    clock_set_sim_mode(false);
    ASSERT(found != NULL, "nearest returned NULL under sim_mode=true");

    message_buffer_destroy(mb);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Message Bus — QoS & Per-Topic Statistics                   */
/* ══════════════════════════════════════════════════════════ */

typedef struct {
    pthread_mutex_t m;
    int count;
    int max_val;   /* max payload value observed */
    int slow_us;   /* per-callback sleep to create backpressure */
} BusCounter;

static void bus_counter_cb(const Message* msg, void* ud) {
    BusCounter* c = (BusCounter*)ud;
    int val = 0;
    if (msg->data_size >= sizeof(int)) memcpy(&val, msg->data, sizeof(int));
    if (c->slow_us > 0) usleep(c->slow_us);
    pthread_mutex_lock(&c->m);
    c->count++;
    if (val > c->max_val) c->max_val = val;
    pthread_mutex_unlock(&c->m);
}

static void test_bus_topic_stats(void) {
    TEST("bus per-topic stats accounting");
    MessageBus* bus = message_bus_create("test_qos_bus");
    ASSERT(bus != NULL, "bus create failed");
    BusCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0 };
    message_bus_subscribe(bus, "t/stats", bus_counter_cb, &c);

    const int N = 10;
    for (int i = 0; i < N; i++) {
        message_bus_publish(bus, "t/stats", "tester", &i, sizeof(i));
        usleep(3000); /* 3ms spacing → measurable frequency */
    }
    usleep(100000); /* let dispatch drain */

    TopicStats st;
    int rc = message_bus_get_topic_stats(bus, "t/stats", &st);
    ASSERT_EQ(rc, 0, "get_topic_stats failed");
    ASSERT_EQ((int)st.publish_count, N, "publish_count wrong");
    ASSERT_EQ((int)st.deliver_count, N, "deliver_count wrong");
    ASSERT_EQ((int)st.subscriber_count, 1, "subscriber_count wrong");
    message_bus_destroy(bus);
    PASS();

    TEST("bus per-topic frequency estimate in sane range");
    /* frequency_hz must be non-zero (regression: was always 0) and derived
     * from the real ~3ms inter-arrival gap, not a mis-scaled value. */
    ASSERT(st.frequency_hz > 1.0 && st.frequency_hz < 100000.0,
           "frequency_hz out of range (%.1f)", st.frequency_hz);
    PASS();
}

static void test_bus_qos_config(void) {
    TEST("bus QoS set/get");
    MessageBus* bus = message_bus_create("test_qos_cfg");
    TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = 8, .policy = QOS_DROP_LATEST,
                   .deadline_ms = 0, .lifespan_ms = 0, .transport = TRANSPORT_INTRA };
    ASSERT_EQ(message_bus_set_topic_qos(bus, "t/cfg", &q), 0, "set_qos failed");
    const TopicQos* got = message_bus_get_topic_qos(bus, "t/cfg");
    ASSERT(got != NULL, "get_qos returned NULL");
    ASSERT_EQ((int)got->depth, 8, "depth wrong");
    ASSERT_EQ((int)got->policy, (int)QOS_DROP_LATEST, "policy wrong");
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_qos_drop_latest(void) {
    TEST("bus QoS DROP_LATEST enforces depth");
    MessageBus* bus = message_bus_create("test_drop_latest");
    TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = 2, .policy = QOS_DROP_LATEST,
                   .deadline_ms = 0, .lifespan_ms = 0, .transport = TRANSPORT_INTRA };
    message_bus_set_topic_qos(bus, "t/dl", &q);
    BusCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 4000 }; /* slow: 4ms */
    message_bus_subscribe(bus, "t/dl", bus_counter_cb, &c);

    const int N = 40;
    for (int i = 0; i < N; i++)
        message_bus_publish(bus, "t/dl", "tester", &i, sizeof(i)); /* burst */
    usleep(400000); /* drain */

    TopicStats st;
    message_bus_get_topic_stats(bus, "t/dl", &st);
    /* Some messages must have been dropped due to depth pressure */
    ASSERT(st.drop_count > 0, "expected drops (got %d)", (int)st.drop_count);
    /* All enqueued messages must eventually be delivered (1 subscriber) */
    ASSERT_EQ((int)st.deliver_count, (int)st.publish_count,
              "deliver != publish (%d vs %d)", (int)st.deliver_count, (int)st.publish_count);
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_qos_drop_oldest(void) {
    TEST("bus QoS DROP_OLDEST keeps newest");
    MessageBus* bus = message_bus_create("test_drop_oldest");
    TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = 2, .policy = QOS_DROP_OLDEST,
                   .deadline_ms = 0, .lifespan_ms = 0, .transport = TRANSPORT_INTRA };
    message_bus_set_topic_qos(bus, "t/do", &q);
    BusCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 4000 }; /* slow: 4ms */
    message_bus_subscribe(bus, "t/do", bus_counter_cb, &c);

    const int N = 40;
    int last_accepted = -1;
    for (int i = 0; i < N; i++) {
        /* R3 硬帽：名额全在回调中时 DROP_OLDEST 如实 ERR_OVERFLOW，
         * 不再超额入队。burst 下末条可能被合法拒绝，断言对象是
         * 「最新一条被接受的消息必须存活」，不是无条件 N-1。 */
        if (message_bus_publish(bus, "t/do", "tester", &i, sizeof(i)) == 0)
            last_accepted = i;
    }
    usleep(400000); /* drain */

    TopicStats st;
    message_bus_get_topic_stats(bus, "t/do", &st);
    ASSERT(st.drop_count > 0, "expected evictions (got %d)", (int)st.drop_count);
    message_bus_destroy(bus);
    /* dispatch thread joined → safe to read counter without lock */
    ASSERT_EQ(c.max_val, last_accepted, "newest accepted must survive (saw max %d)", c.max_val);
    PASS();
}

static void test_bus_long_topic_truncation(void) {
    /* ①b: 超长 topic 一律拒绝，绝不截断——截断会让仅尾部不同的两个
     * topic 碰撞误投（旧断言"映射到一个截断条目"正是该假成功形态）。 */
    TEST("bus long topic (>cap-1) rejected, never truncated");
    MessageBus* bus = message_bus_create("test_long_topic");
    char topic[MSG_BUS_MAX_TOPIC_LEN + 8];
    memset(topic, 'a', sizeof(topic) - 1);
    topic[sizeof(topic) - 1] = '\0';
    int v = 1;
    ASSERT_EQ(message_bus_publish(bus, topic, "tester", &v, sizeof(v)),
              ERR_INVALID_PARAM, "long topic publish must reject");
    TopicStats st[4];
    int n = message_bus_get_all_topic_stats(bus, st, 4);
    ASSERT_EQ(n, 0, "rejected publish must not create topic entry (got %d)", n);
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_qos_lifespan(void) {
    TEST("bus QoS lifespan_ms drops stale messages");
    MessageBus* bus = message_bus_create("test_lifespan");
    /* 5ms lifespan: messages waiting in queue longer than 5ms must be dropped */
    TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = MSG_BUS_QUEUE_SIZE, .policy = QOS_DROP_LATEST,
                   .deadline_ms = 0, .lifespan_ms = 5, .transport = TRANSPORT_INTRA };
    message_bus_set_topic_qos(bus, "t/ls", &q);
    /* Slow subscriber: 20ms per callback — causes later messages to wait > 5ms lifespan */
    BusCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 20000 };
    message_bus_subscribe(bus, "t/ls", bus_counter_cb, &c);

    /* Burst of 5 messages. After msg1 starts being dispatched (20ms),
     * msgs 2-5 have been waiting >5ms and should be dropped by lifespan check. */
    const int N = 5;
    for (int i = 0; i < N; i++)
        message_bus_publish(bus, "t/ls", "tester", &i, sizeof(i));
    usleep(300000); /* drain (N * 20ms + margin) */

    TopicStats st;
    message_bus_get_topic_stats(bus, "t/ls", &st);
    /* At least one message must have been dropped due to lifespan */
    ASSERT(st.drop_count > 0, "expected lifespan drops (got %d, published=%d)",
           (int)st.drop_count, (int)st.publish_count);
    message_bus_destroy(bus);
    PASS();
}

static void test_bus_qos_deadline_violations(void) {
    TEST("bus QoS deadline_ms detects slow dispatch");
    MessageBus* bus = message_bus_create("test_deadline");
    /* Very tight deadline: 1ms. With a slow subscriber the dispatch will exceed it. */
    TopicQos q = { .reliability = QOS_BEST_EFFORT, .depth = MSG_BUS_QUEUE_SIZE, .policy = QOS_DROP_OLDEST,
                   .deadline_ms = 1, .lifespan_ms = 0, .transport = TRANSPORT_INTRA };
    message_bus_set_topic_qos(bus, "t/dl2", &q);
    BusCounter c = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 5000 }; /* 5ms per callback, much greater than 1ms deadline */
    message_bus_subscribe(bus, "t/dl2", bus_counter_cb, &c);

    const int N = 5;
    for (int i = 0; i < N; i++) {
        message_bus_publish(bus, "t/dl2", "tester", &i, sizeof(i));
        usleep(2000); /* 2ms between publishes — enough to age messages in queue */
    }
    usleep(200000); /* drain */

    TopicStats st;
    message_bus_get_topic_stats(bus, "t/dl2", &st);
    /* With 5ms callback and 1ms deadline, at least some dispatches must have violated */
    ASSERT(st.deadline_violations > 0,
           "expected deadline violations (got %d published %d)",
           (int)st.deadline_violations, (int)st.publish_count);
    message_bus_destroy(bus);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Main                                                       */
/* ══════════════════════════════════════════════════════════ */

/* ══════════════════════════════════════════════════════════ */
/* Clock Service Tests                                        */
/* ══════════════════════════════════════════════════════════ */

static void test_clock_real_mode(void) {
    TEST("clock real mode returns non-zero");
    clock_set_sim_mode(false);
    uint64_t t = clock_now_us();
    ASSERT(t > 0, "real clock_now_us should be non-zero");

    TEST("clock real mode is_sim_mode = false");
    ASSERT(!clock_is_sim_mode(), "should not be in sim mode");

    TEST("clock real mode advances with time");
    uint64_t t2 = clock_now_us();
    ASSERT(t2 >= t, "monotonic clock must not go backwards");
    PASS();
}

static void test_clock_sim_mode(void) {
    TEST("clock sim_mode set/get");
    clock_set_sim_mode(true);
    ASSERT(clock_is_sim_mode(), "is_sim_mode should be true after set");

    TEST("clock sim set/get time");
    clock_set_sim_time(1000000ULL);
    ASSERT(clock_now_us() == 1000000ULL, "sim time should match set value");

    TEST("clock advance_us accumulates");
    clock_set_sim_time(0);
    clock_advance_us(5000);
    clock_advance_us(3000);
    ASSERT(clock_now_us() == 8000ULL, "advance_us should accumulate: expected 8000");

    TEST("clock advance_us no-op in real mode");
    clock_set_sim_mode(false);
    uint64_t before = clock_now_us();
    clock_advance_us(1000000ULL); /* should have no effect */
    uint64_t after = clock_now_us();
    /* In real mode, now returns CLOCK_MONOTONIC, not the sim counter */
    ASSERT(after >= before, "real clock still monotonic after advance_us no-op");

    /* Restore clean state */
    clock_set_sim_mode(false);
    PASS();
}

static void test_clock_step_us(void) {
    TEST("clock step_us set/get");
    clock_set_step_us(50000ULL); /* 50 ms */
    ASSERT(clock_get_step_us() == 50000ULL, "step_us should match set value");

    TEST("clock step_us non-sim-mode returns 0 after reset");
    clock_set_step_us(0);
    ASSERT(clock_get_step_us() == 0, "step_us should be 0 after reset");

    /* Reset to known clean state */
    clock_set_sim_mode(false);
    PASS();
}

static void test_clock_sim_loop(void) {
    TEST("clock sim loop tick-driven");
    clock_set_sim_mode(true);
    clock_set_sim_time(0);
    clock_set_step_us(10000ULL); /* 10 ms per step */

    const int STEPS = 5;
    for (int i = 0; i < STEPS; i++)
        clock_advance_us(clock_get_step_us());

    uint64_t expected = (uint64_t)STEPS * 10000ULL;
    ASSERT(clock_now_us() == expected,
           "after %d steps of 10ms, sim_time should be %llu us (got %llu)",
           STEPS, (unsigned long long)expected, (unsigned long long)clock_now_us());

    /* Clean up */
    clock_set_sim_mode(false);
    clock_set_step_us(0);
    PASS();
}

static void test_clock_monotonic_wall_us(void) {
    TEST("clock_now_monotonic_wall_us non-zero in real mode");
    clock_set_sim_mode(false);
    uint64_t t = clock_now_monotonic_wall_us();
    ASSERT(t > 0, "wall monotonic clock should be non-zero");

    TEST("clock_now_monotonic_wall_us advances with real time");
    uint64_t t2 = clock_now_monotonic_wall_us();
    ASSERT(t2 >= t, "wall monotonic clock must not go backwards");

    TEST("clock_now_monotonic_wall_us unaffected by sim mode");
    /* 仿真模式下 clock_now_us() 被冻结在注入值，而 wall clock 仍应真实推进。
     * 这正是延迟统计改用本函数的原因：避免固定步长逻辑时钟污染延迟测量。 */
    clock_set_sim_mode(true);
    clock_set_sim_time(1000000ULL); /* 冻结逻辑时间 */
    uint64_t w1 = clock_now_monotonic_wall_us();
    uint64_t s1 = clock_now_us();
    ASSERT(s1 == 1000000ULL, "sim time should be frozen at injected value");
    /* 忙等一小段墙钟时间，确认 wall clock 推进而 sim clock 不动 */
    volatile uint64_t spin = 0;
    for (int i = 0; i < 1000000; i++) spin += i;
    (void)spin;
    uint64_t w2 = clock_now_monotonic_wall_us();
    uint64_t s2 = clock_now_us();
    ASSERT(w2 > w1, "wall monotonic clock must advance even in sim mode");
    ASSERT(s2 == s1, "sim time must stay frozen (no advance_us called)");

    /* Clean up */
    clock_set_sim_mode(false);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* Scenario Loader Tests                                      */
/* ══════════════════════════════════════════════════════════ */

static void test_scenario_load_null(void) {
    TEST("scenario_load NULL path returns NULL");
    ASSERT(scenario_load(NULL) == NULL, "NULL path should return NULL");

    TEST("scenario_load missing file returns NULL");
    ASSERT(scenario_load("/tmp/nonexistent_scenario_xyz.json") == NULL,
           "missing file should return NULL");
    PASS();
}

/* ── Scenario Loader 测试夹具 ──────────────────────────────
 * 单元测试不应依赖 scenarios/ 目录的具体场景文件（那是集成测试的事）。
 * 这里用内嵌 JSON 字符串写到 /tmp 临时文件，测 scenario_loader 的解析能力。
 * 场景回归由 tools/scenario_regression.py + scenarios/suite.json 负责。
 */

static const char* TEST_SCENARIO_BASIC =
    "{\n"
    "  \"name\": \"test_basic\",\n"
    "  \"description\": \"unit test fixture\",\n"
    "  \"random_seed\": 42,\n"
    "  \"duration_s\": 60.0,\n"
    "  \"lighting\": \"night\",\n"
    "  \"weather\": \"fog\",\n"
    "  \"visibility_m\": 60.0,\n"
    "  \"ego\": {\"x\": 0.0, \"y\": -1.75, \"heading\": 0.0, \"init_speed\": 5.0},\n"
    "  \"actors\": [\n"
    "    {\"id\": 0, \"type\": \"car\", \"x\": 35.0, \"y\": -1.75, \"vx\": 7.0, \"vy\": 0.0, \"len\": 4.6, \"wid\": 2.0},\n"
    "    {\"id\": 1, \"type\": \"pedestrian\", \"x\": 50.0, \"y\": -3.0, \"vx\": 0.0, \"vy\": 1.0, \"len\": 0.5, \"wid\": 0.5}\n"
    "  ],\n"
    "  \"pass_criteria\": {\"no_collision\": true, \"max_duration_s\": 60.0, \"min_avg_speed_mps\": 5.0}\n"
    "}\n";

static const char* TEST_SCENARIO_ROUTE =
    "{\n"
    "  \"name\": \"test_route\",\n"
    "  \"random_seed\": 11,\n"
    "  \"ego\": {\"x\": 0.0, \"y\": -1.75, \"init_speed\": 12.0},\n"
    "  \"actors\": [],\n"
    "  \"route\": [\n"
    "    {\"trigger_x\": 60.0, \"target_lane\": 1,  \"label\": \"lane_change_right\"},\n"
    "    {\"trigger_x\": 120.0, \"target_lane\": -1, \"label\": \"return_left\"}\n"
    "  ],\n"
    "  \"pass_criteria\": {\"no_collision\": true}\n"
    "}\n";

/* 把 JSON 字符串写到 /tmp 临时文件，返回路径（静态缓冲区，调用者立即使用）。
 * 失败时返回 NULL。文件由调用者负责删除。 */
static const char* _write_fixture(const char* tag, const char* json) {
    static char path[256];
    snprintf(path, sizeof(path), "/tmp/flowengine_test_%s.json", tag);
    FILE* fp = fopen(path, "w");
    if (!fp) return NULL;
    fputs(json, fp);
    fclose(fp);
    return path;
}

static void test_scenario_load_basic(void) {
    const char* path = _write_fixture("basic", TEST_SCENARIO_BASIC);
    ASSERT(path != NULL, "fixture write failed");

    TEST("scenario_load fixture (basic) succeeds");
    ScenarioConfig* sc = scenario_load(path);
    ASSERT(sc != NULL, "scenario_load should succeed for basic fixture");

    TEST("scenario name matches");
    ASSERT(strcmp(sc->name, "test_basic") == 0,
           "name mismatch: got '%s'", sc->name);

    TEST("scenario random_seed is 42");
    ASSERT(sc->random_seed == 42u, "random_seed should be 42 (got %u)", sc->random_seed);

    TEST("scenario actor_count is 2");
    ASSERT_EQ(sc->actor_count, 2, "actor_count wrong");

    TEST("scenario actor[0] is car at x=35");
    ASSERT(strcmp(sc->actors[0].type, "car") == 0,
           "actor[0] type should be 'car' (got '%s')", sc->actors[0].type);
    ASSERT(fabs(sc->actors[0].x - 35.0) < 0.01,
           "actor[0].x should be 35.0 (got %.2f)", sc->actors[0].x);

    TEST("scenario actor[1] is pedestrian");
    ASSERT(strcmp(sc->actors[1].type, "pedestrian") == 0,
           "actor[1] type should be 'pedestrian' (got '%s')", sc->actors[1].type);

    TEST("scenario ego initial state");
    ASSERT(fabs(sc->ego.y - (-1.75)) < 0.01,
           "ego.y should be -1.75 (got %.2f)", sc->ego.y);
    ASSERT(fabs(sc->ego.init_speed - 5.0) < 0.01,
           "ego.init_speed should be 5.0 (got %.2f)", sc->ego.init_speed);

    TEST("scenario environment state");
    ASSERT(sc->lighting == SCENARIO_LIGHT_NIGHT, "lighting should be night");
    ASSERT(strcmp(sc->weather, "fog") == 0, "weather should be fog");
    ASSERT(fabs(sc->visibility_m - 60.0) < 0.01, "visibility should be 60m");

    TEST("scenario pass_criteria no_collision");
    ASSERT(sc->criteria.no_collision, "no_collision should be true");

    scenario_free(sc);
    remove(path);
    PASS();
}

static void test_scenario_load_with_route(void) {
    const char* path = _write_fixture("route", TEST_SCENARIO_ROUTE);
    ASSERT(path != NULL, "fixture write failed");

    TEST("scenario_load fixture (route) succeeds");
    ScenarioConfig* sc = scenario_load(path);
    ASSERT(sc != NULL, "scenario_load should succeed for route fixture");

    TEST("scenario route fixture has 2 route steps");
    ASSERT_EQ(sc->route_count, 2, "route_count wrong");

    TEST("scenario route step[0] trigger_x/target_lane");
    ASSERT(sc->route[0].trigger_x == 60.0, "trigger_x mismatch (got %.1f)", sc->route[0].trigger_x);
    ASSERT_EQ(sc->route[0].target_lane, 1, "target_lane mismatch");

    TEST("scenario route step[1] returns to origin lane");
    ASSERT_EQ(sc->route[1].target_lane, -1, "target_lane mismatch");

    scenario_free(sc);
    remove(path);
    PASS();
}

static void test_scenario_to_json(void) {
    const char* path = _write_fixture("tojson", TEST_SCENARIO_BASIC);
    ASSERT(path != NULL, "fixture write failed");

    ScenarioConfig* sc = scenario_load(path);
    ASSERT(sc != NULL, "scenario_load should succeed for to_json fixture");

    TEST("scenario_to_json returns non-NULL");
    char* json = scenario_to_json(sc);
    ASSERT(json != NULL, "scenario_to_json should return non-NULL");

    TEST("scenario_to_json contains name field");
    ASSERT(strstr(json, "test_basic") != NULL,
           "JSON output should contain scenario name");

    TEST("scenario_to_json contains actors array");
    ASSERT(strstr(json, "actors") != NULL,
           "JSON output should contain 'actors'");

    free(json);
    scenario_free(sc);
    remove(path);
    PASS();
}

static void test_scenario_free_null(void) {
    TEST("scenario_free NULL is safe");
    scenario_free(NULL); /* must not crash */
    PASS();
}

/* ── ⑨ 加载失败显式化负例（2026-12-18）──────────────────────
 * 声明的 map/route 解析失败默认 scenario_load 返回 NULL；
 * FLOW_SCENARIO_LOAD_LENIENT=1 时降级加载且 degraded 可见。 */
static void test_scenario_load_declared_map_missing(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    const char* path = _write_fixture("map_missing",
        "{\"name\":\"map_missing\",\"duration_s\":10,"
        "\"map_file\":\"/tmp/kun9_no_such_map_xyz/map.json\","
        "\"ego\":{\"x\":0,\"y\":-1.75},\"actors\":[]}");
    TEST("declared map_file missing -> load fails (strict)");
    ASSERT(scenario_load(path) == NULL,
           "missing declared map must fail, not load without roads");

    TEST("declared map_file missing -> lenient loads DEGRADED visibly");
    setenv("FLOW_SCENARIO_LOAD_LENIENT", "1", 1);
    ScenarioConfig* sc = scenario_load(path);
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    ASSERT(sc != NULL, "lenient mode should load degraded");
    ASSERT(sc->load_degraded, "load_degraded must be set");
    ASSERT(sc->load_degraded_reason[0] != '\0',
           "degraded reason must name the failure");
    ASSERT(sc->road_network_json == NULL,
           "degraded load must not fabricate a road network");
    scenario_free(sc);
    remove(path);
    PASS();
}

static void test_scenario_load_map_id_traversal(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    const char* path = _write_fixture("map_id_trav",
        "{\"name\":\"trav\",\"duration_s\":10,"
        "\"map_id\":\"../../etc\","
        "\"ego\":{\"x\":0,\"y\":-1.75},\"actors\":[]}");
    TEST("map_id path traversal -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "map_id with ../ must be rejected");
    remove(path);
    PASS();
}

static void test_scenario_load_route_chain_missing_road(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    const char* map_path = _write_fixture("kun9_map",
        "{\"roads\":[{\"id\":\"r0\",\"centerline\":[[0,0],[100,0]],"

        "\"lanes\":[{\"id\":\"r0.lane.1\","
        "\"direction\":1,\"index\":1,\"width\":3.5,"
        "\"centerline\":[[0,0],[100,0]],\"successors\":[]}]}]}");
    char map_abs[256];
    snprintf(map_abs, sizeof(map_abs), "%s", map_path);
    const char* routes_path = _write_fixture("kun9_routes",
        "{\"routes\":[{\"id\":\"main\",\"road_chain\":[\"r0\",\"r_missing\"]}]}");
    char routes_abs[256];
    snprintf(routes_abs, sizeof(routes_abs), "%s", routes_path);
    char scen[1024];
    snprintf(scen, sizeof(scen),
             "{\"name\":\"route_missing\",\"duration_s\":10,"
             "\"map_file\":\"%s\",\"route_file\":\"%s\",\"route_id\":\"main\","
             "\"ego\":{\"x\":0,\"y\":-1.75},\"actors\":[]}",
             map_abs, routes_abs);
    const char* path = _write_fixture("route_missing", scen);
    TEST("route chain references missing road -> load fails (no full fallback)");
    ASSERT(scenario_load(path) == NULL,
           "broken route chain must fail, not fall back to full road network");
    remove(path);
    remove(map_abs);
    remove(routes_abs);
    PASS();
}

static void test_scenario_load_malformed(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    const char* path = _write_fixture("root_array", "[1,2,3]");
    TEST("scenario root not an object -> load fails");
    ASSERT(scenario_load(path) == NULL, "array root must fail");
    remove(path);

    path = _write_fixture("neg_duration",
        "{\"name\":\"neg\",\"duration_s\":-5,\"actors\":[]}");
    TEST("negative duration_s -> load fails");
    ASSERT(scenario_load(path) == NULL, "negative duration must fail");
    remove(path);
    PASS();
}

static void test_scenario_load_truncation_visible(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    /* 17 个红绿灯 > SCENARIO_MAX_TRAFFIC_LIGHTS=16 */
    char json[4096];
    int off = snprintf(json, sizeof(json),
                       "{\"name\":\"trunc\",\"duration_s\":10,\"actors\":[],"
                       "\"traffic_lights\":[");
    for (int i = 0; i < 17; i++)
        off += snprintf(json + off, sizeof(json) - (size_t)off,
                        "%s{\"id\":%d,\"x\":%d,\"red_s\":10,\"yellow_s\":3,"
                        "\"green_s\":10}", i ? "," : "", i, i * 100);
    snprintf(json + off, sizeof(json) - (size_t)off, "]}");
    const char* path = _write_fixture("trunc", json);
    TEST("array over cap -> truncated counted + degraded visible");
    ScenarioConfig* sc = scenario_load(path);
    ASSERT(sc != NULL, "truncation alone should not fail the load");
    ASSERT_EQ(sc->traffic_light_count, SCENARIO_MAX_TRAFFIC_LIGHTS,
              "traffic lights capped");
    ASSERT(sc->load_truncated_items >= 1,
           "truncated items must be counted (got %d)",
           sc->load_truncated_items);
    ASSERT(sc->load_degraded, "truncation must mark load_degraded");
    scenario_free(sc);
    remove(path);
    PASS();
}


/* ── ⑨ R2 负例（2026-12-18 两席必须改）──────────────────────────
 * 内嵌 road_network 绕过、字段名拼写、尾随垃圾/重复键、畸形条目
 * 跳过计数、候选非首选 degraded、landmarks 超上限不注入。 */
static void test_scenario_load_embedded_network_bypass(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    const char* path = _write_fixture("rn_conflict",
        "{\"name\":\"x\",\"duration_s\":10,\"map_file\":\"nope.json\","
        "\"road_network\":{\"edges\":[{\"id\":0,\"lanes\":2,\"nodes\":[[0,0],[100,0]]}]},\"actors\":[]}");
    TEST("embedded road_network + declared map -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "conflicting road sources must fail, not ignore declaration");
    remove(path);

    path = _write_fixture("rn_empty",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{},\"actors\":[]}");
    TEST("embedded road_network {} -> load fails");
    ASSERT(scenario_load(path) == NULL, "empty embedded network must fail");
    remove(path);

    path = _write_fixture("rn_null",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":null,\"actors\":[]}");
    TEST("embedded road_network null -> load fails");
    ASSERT(scenario_load(path) == NULL, "null embedded network must fail");
    remove(path);

    path = _write_fixture("rn_bad_edges",
        "{\"name\":\"x\",\"duration_s\":10,"
        "\"road_network\":{\"edges\":\"notarray\"},\"actors\":[]}");
    TEST("embedded edges not array -> load fails");
    ASSERT(scenario_load(path) == NULL, "malformed edges must fail");
    remove(path);

    path = _write_fixture("rn_dup_edge",
        "{\"name\":\"x\",\"duration_s\":10,"
        "\"road_network\":{\"edges\":[{\"id\":0,\"lanes\":2,\"nodes\":[[0,0],[100,0]]},{\"id\":0,\"lanes\":2,\"nodes\":[[0,0],[100,0]]}]},\"actors\":[]}");
    TEST("embedded duplicate edge id -> load fails");
    ASSERT(scenario_load(path) == NULL, "duplicate edge id must fail");
    remove(path);

    path = _write_fixture("rn_ok",
        "{\"name\":\"x\",\"duration_s\":10,"
        "\"road_network\":{\"edges\":[{\"id\":0,\"type\":\"urban\",\"lanes\":2,"
        "\"lane_width\":3.5,\"nodes\":[[0,0],[100,0]]}]},\"actors\":[]}");
    TEST("valid embedded road_network loads clean");
    ScenarioConfig* sc = scenario_load(path);
    ASSERT(sc != NULL, "valid embedded network should load");
    ASSERT(!sc->load_degraded, "valid embedded network must not degrade");
    scenario_free(sc);
    remove(path);
    PASS();
}

static void test_scenario_load_field_spelling_and_types(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    const char* path = _write_fixture("map_fil",
        "{\"name\":\"x\",\"duration_s\":10,\"map_fil\":\"map.json\",\"actors\":[]}");
    TEST("misspelled map_fil -> load fails (not silent no-map)");
    ASSERT(scenario_load(path) == NULL,
           "near-miss critical field must fail");
    remove(path);

    path = _write_fixture("unknown_field",
        "{\"name\":\"x\",\"duration_s\":10,\"frobnicate\":3,\"actors\":[]}");
    TEST("unknown benign field -> loads DEGRADED visibly");
    ScenarioConfig* sc = scenario_load(path);
    ASSERT(sc != NULL, "unknown benign field should not block load");
    ASSERT(sc->load_degraded, "unknown field must mark degraded");
    ASSERT(strstr(sc->load_degraded_reason, "frobnicate") != NULL,
           "reason must name unknown field: %s", sc->load_degraded_reason);
    scenario_free(sc);
    remove(path);

    path = _write_fixture("actors_not_array",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":{}}");
    TEST("actors wrong type -> load fails");
    ASSERT(scenario_load(path) == NULL, "known field wrong type must fail");
    remove(path);

    path = _write_fixture("comment_ok",
        "{\"name\":\"x\",\"duration_s\":10,\"_comment\":\"hi\",\"actors\":[]}");
    TEST("_comment field allowed clean");
    sc = scenario_load(path);
    ASSERT(sc != NULL && !sc->load_degraded,
           "_-prefixed field must not degrade");
    scenario_free(sc);
    remove(path);
    PASS();
}

static void test_scenario_load_strict_json(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    const char* path = _write_fixture("trailing",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":[]} GARBAGE{}");
    TEST("trailing garbage after JSON -> load fails");
    ASSERT(scenario_load(path) == NULL, "trailing garbage must fail");
    remove(path);

    path = _write_fixture("dup_key",
        "{\"name\":\"x\",\"duration_s\":10,\"map_file\":\"a.json\","
        "\"map_file\":\"b.json\",\"actors\":[]}");
    TEST("duplicate key -> load fails");
    ASSERT(scenario_load(path) == NULL, "duplicate key must fail");
    remove(path);
    PASS();
}

static void test_scenario_load_malformed_entries_counted(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    const char* path = _write_fixture("bad_actors",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":[42,\"x\","
        "{\"id\":7,\"type\":\"car\",\"x\":10,\"y\":-1.75}]}");
    TEST("malformed actors skipped+counted, valid compacted");
    ScenarioConfig* sc = scenario_load(path);
    ASSERT(sc != NULL, "malformed entries should not block load");
    ASSERT_EQ(sc->actor_count, 1, "only valid actor kept");
    ASSERT_EQ(sc->actors[0].id, 7, "valid actor compacted to slot 0");
    ASSERT(sc->load_truncated_items >= 2,
           "skipped must be counted (got %d)", sc->load_truncated_items);
    ASSERT(sc->load_degraded, "skipped must mark degraded");
    scenario_free(sc);
    remove(path);

    path = _write_fixture("bad_density",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":[],"
        "\"traffic_density\":{\"cars_per_km\":5,\"time_windows\":["
        "{\"start\":0,\"end\":10,\"multiplier\":2},{\"start\":\"bad\"},42]}}");
    TEST("malformed density windows skipped+counted");
    sc = scenario_load(path);
    ASSERT(sc != NULL, "density fixture should load");
    ASSERT_EQ(sc->traffic_density.time_window_count, 1,
              "only valid window kept");
    ASSERT(sc->load_truncated_items >= 2,
           "skipped windows counted (got %d)", sc->load_truncated_items);
    scenario_free(sc);
    remove(path);
    PASS();
}

static void test_scenario_load_candidate_and_landmarks(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    /* map 在 cwd 候选（第 3 候选）命中：scenario 在 /tmp/kun9_cand/ 下，
     * map_file 相对名只在 cwd 存在。用绝对路径同样走第 3 候选。 */
    char map_json[8192];
    int off = snprintf(map_json, sizeof(map_json),
                       "{\"roads\":[{\"id\":\"r0\",\"centerline\":[[0,0],[100,0]],"

                       "\"lanes\":[{\"id\":\"r0.lane.1\","
                       "\"direction\":1,\"index\":1,\"width\":3.5,"
                       "\"centerline\":[[0,0],[100,0]],\"successors\":[]}]}],"
                       "\"landmarks\":{\"traffic_lights\":[");
    for (int i = 0; i < 20; i++)
        off += snprintf(map_json + off, sizeof(map_json) - (size_t)off,
                        "%s{\"id\":%d,\"x\":%d,\"y_lane\":-1.75,\"red_s\":10,"
                        "\"yellow_s\":3,\"green_s\":10}", i ? "," : "", i, i);
    snprintf(map_json + off, sizeof(map_json) - (size_t)off, "]}}");
    const char* map_path = _write_fixture("kun9_lm_map", map_json);
    char map_abs[256];
    snprintf(map_abs, sizeof(map_abs), "%s", map_path);
    char scen[1024];
    snprintf(scen, sizeof(scen),
             "{\"name\":\"lm\",\"duration_s\":10,\"map_file\":\"%s\","
             "\"ego\":{\"x\":0,\"y\":-1.75},\"actors\":[]}", map_abs);
    const char* path = _write_fixture("lm_scen", scen);
    TEST("landmarks over cap -> none injected, degraded counted");
    ScenarioConfig* sc = scenario_load(path);
    ASSERT(sc != NULL, "landmarks scenario should load degraded");
    ASSERT_EQ(sc->traffic_light_count, 0,
              "over-cap unbound landmarks must not inject arbitrary subset");
    ASSERT(sc->load_degraded, "landmarks drop must mark degraded");
    ASSERT(sc->load_truncated_items >= 20,
           "dropped landmarks counted (got %d)", sc->load_truncated_items);
    ASSERT(strstr(sc->load_degraded_reason, "landmarks") != NULL,
           "reason must name landmarks: %s", sc->load_degraded_reason);
    scenario_free(sc);
    remove(path);
    remove(map_abs);
    PASS();
}


/* ── ⑨ R3 负例（2026-12-18 两席 8.7/8.6 必须改）──────────────────
 * NUL 尾随绕过严格 JSON、_map_file 下划线后门、空 edge 冒充有图、
 * 大小写拼写、嵌套字段拼写、双 map 声明、landmarks 上限内未绑定。 */
static void test_scenario_load_r3_hardening(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    const char* nul_path = "/tmp/flowengine_test_nul_tail.json";
    FILE* fp = fopen(nul_path, "wb");
    const char* body = "{\"name\":\"x\",\"duration_s\":10,\"actors\":[]}";
    fwrite(body, 1, strlen(body), fp);
    fputc('\0', fp);
    fputs("GARBAGE_TAIL", fp);
    fclose(fp);
    TEST("NUL byte + trailing garbage -> load fails");
    ASSERT(scenario_load(nul_path) == NULL,
           "NUL-spliced file must fail strict JSON");
    remove(nul_path);

    const char* path = _write_fixture("underscore_map",
        "{\"name\":\"x\",\"duration_s\":10,\"_map_file\":\"nope.json\","
        "\"actors\":[]}");
    TEST("_map_file underscore bypass -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "underscore-prefixed critical field must fail, not silent no-map");
    remove(path);

    path = _write_fixture("upper_map",
        "{\"name\":\"x\",\"duration_s\":10,\"MAP_FILE\":\"nope.json\","
        "\"actors\":[]}");
    TEST("MAP_FILE case-variant spelling -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "case-variant critical field must fail, not just degrade");
    remove(path);

    path = _write_fixture("id_only_edge",
        "{\"name\":\"x\",\"duration_s\":10,"
        "\"road_network\":{\"edges\":[{\"id\":1}]},\"actors\":[]}");
    TEST("id-only edge (no geometry) -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "edge without geometry/lanes must not pass as a road network");
    remove(path);

    path = _write_fixture("mixed_id_dup",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":1,\"lanes\":2,\"nodes\":[[0,0],[100,0]]},"
        "{\"id\":\"1\",\"lanes\":2,\"nodes\":[[0,0],[100,0]]}]},\"actors\":[]}");
    TEST("numeric id 1 and string id \"1\" duplicate -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "normalized duplicate edge id must fail");
    remove(path);

    path = _write_fixture("huge_id",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":1e300,\"lanes\":2,\"nodes\":[[0,0],[100,0]]}]},\"actors\":[]}");
    TEST("huge numeric edge id -> load fails (no UB cast)");
    ASSERT(scenario_load(path) == NULL, "out-of-range edge id must fail");
    remove(path);

    path = _write_fixture("bad_route_chain",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"nodes\":[[0,0],[100,0]]}],"
        "\"route_chain\":[0,99]},\"actors\":[]}");
    TEST("route_chain references unknown edge -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "dangling route_chain reference must fail");
    remove(path);

    path = _write_fixture("ego_typo",
        "{\"name\":\"x\",\"duration_s\":10,"
        "\"ego\":{\"x\":0,\"init_speeed\":5},\"actors\":[]}");
    TEST("nested ego field typo -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "ego.init_speeed must fail, not silent default speed");
    remove(path);

    path = _write_fixture("pass_typo",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":[],"
        "\"pass_criteria\":{\"min_avg_speed_mp\":5}}");
    TEST("nested pass_criteria typo -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "pass_criteria threshold typo must fail, not silent default");
    remove(path);

    path = _write_fixture("actor_typo",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":["
        "{\"id\":1,\"type\":\"car\",\"x\":10,\"y\":0,\"vxx\":3}]}");
    TEST("nested actors[] field typo -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "actors[].vxx must fail, not silent zero velocity");
    remove(path);

    path = _write_fixture("dual_map",
        "{\"name\":\"x\",\"duration_s\":10,\"map_file\":\"a.json\","
        "\"map_id\":\"somemap\",\"actors\":[]}");
    TEST("map_file + map_id together -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "dual map declaration must fail, not silent winner");
    remove(path);

    const char* map_path = _write_fixture("kun9_lm_small_map",
        "{\"roads\":[{\"id\":\"r0\",\"centerline\":[[0,0],[100,0]],"

        "\"lanes\":[{\"id\":\"r0.lane.1\","
        "\"direction\":1,\"index\":1,\"width\":3.5,"
        "\"centerline\":[[0,0],[100,0]],\"successors\":[]}]}],"
        "\"landmarks\":{\"traffic_lights\":["
        "{\"id\":0,\"x\":10,\"y_lane\":-1.75,\"red_s\":10,\"yellow_s\":3,"
        "\"green_s\":10}]}}");
    char map_abs[256];
    snprintf(map_abs, sizeof(map_abs), "%s", map_path);
    char scen[1024];
    snprintf(scen, sizeof(scen),
             "{\"name\":\"lm2\",\"duration_s\":10,\"map_file\":\"%s\","
             "\"ego\":{\"x\":0,\"y\":-1.75},\"actors\":[]}", map_abs);
    path = _write_fixture("lm_small_scen", scen);
    TEST("landmarks within cap injected but DEGRADED unbound");
    ScenarioConfig* sc = scenario_load(path);
    ASSERT(sc != NULL, "small landmarks scenario should load");
    ASSERT_EQ(sc->traffic_light_count, 1, "within-cap light injected");
    ASSERT(sc->load_degraded, "unbound landmarks must mark degraded");
    ASSERT(strstr(sc->load_degraded_reason, "unbound") != NULL,
           "reason must name unbound landmarks: %s",
           sc->load_degraded_reason);
    scenario_free(sc);
    remove(path);
    remove(map_abs);
    PASS();
}

/* ══════════════════════════════════════════════════════════ */
/* NMEA 0183 Parser Tests (real GPS sensor format)             */
/* ══════════════════════════════════════════════════════════ */


/* ── ⑨ R4 负例（2026-12-18 两席 8.8/8.8 必须改）──────────────────
 * 退化几何（零长折线 / lanes:[null] / lanes:1.5）、长下划线键前缀
 * 绕过、判定面子对象与条目层嵌套拼写、map 条目内重复键、
 * length_m-only 声明几何 degraded、空 route_chain。 */
static void test_scenario_load_r4_hardening(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    const char* path = _write_fixture("degenerate_edge",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":[null],\"nodes\":[[0,0],[0,0]]}]},\"actors\":[]}");
    TEST("zero-length polyline + lanes [null] -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "degenerate edge must not pass as a road network");
    remove(path);

    path = _write_fixture("frac_lanes",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":1.5,\"length_m\":0.001}]},\"actors\":[]}");
    TEST("lanes 1.5 + length_m 0.001 -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "fractional lanes / sub-threshold length must fail");
    remove(path);

    path = _write_fixture("lane_count_mismatch",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"lane_count\":3,\"nodes\":[[0,0],[100,0]]}]},"
        "\"actors\":[]}");
    TEST("lane_count != lanes -> load fails");
    ASSERT(scenario_load(path) == NULL, "lane_count mismatch must fail");
    remove(path);

    path = _write_fixture("length_only_edge",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"length_m\":180}]},\"actors\":[]}");
    TEST("length_m-only edge loads DEGRADED (no downstream consumer)");
    ScenarioConfig* sc = scenario_load(path);
    ASSERT(sc != NULL, "length_m-only edge should load degraded");
    ASSERT(sc->load_degraded, "declared-only geometry must mark degraded");
    ASSERT(strstr(sc->load_degraded_reason, "no downstream") != NULL,
           "reason must name unconsumed geometry: %s",
           sc->load_degraded_reason);
    scenario_free(sc);
    remove(path);

    path = _write_fixture("empty_chain",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"nodes\":[[0,0],[100,0]]}],"
        "\"route_chain\":[]},\"actors\":[]}");
    TEST("empty route_chain -> load fails");
    ASSERT(scenario_load(path) == NULL, "empty route_chain must fail");
    remove(path);

    char long_key[256];
    int off = snprintf(long_key, sizeof(long_key),
        "{\"name\":\"x\",\"duration_s\":10,\"_map_file");
    for (int i = 0; i < 41; i++) long_key[off++] = 'x';
    snprintf(long_key + off, sizeof(long_key) - (size_t)off,
             "\":\"nope.json\",\"actors\":[]}");
    path = _write_fixture("long_underscore", long_key);
    TEST("long underscore key with known prefix -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "_map_file + 41 x must fail, not silent zero-warning load");
    remove(path);

    path = _write_fixture("l3_expect_typo",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":[],"
        "\"pass_criteria\":{\"l3_expect\":{\"tor_reqested\":true}}}");
    TEST("pass_criteria.l3_expect typo -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "l3_expect threshold typo must fail, not silent default");
    remove(path);

    path = _write_fixture("beat_typo",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":[],"
        "\"choreography\":{\"beats\":[{\"t\":1,\"actor\":1,\"actt\":\"go\"}]}}");
    TEST("choreography.beats[] typo -> load fails");
    ASSERT(scenario_load(path) == NULL, "beats[].actt must fail");
    remove(path);

    path = _write_fixture("etc_gate_typo",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":[],"
        "\"etc_gates\":[{\"id\":1,\"x\":10,\"y\":0,\"pass_throug\":true}]}");
    TEST("etc_gates[] typo -> load fails");
    ASSERT(scenario_load(path) == NULL, "etc_gates[].pass_throug must fail");
    remove(path);

    path = _write_fixture("density_window_typo",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":[],"
        "\"traffic_density\":{\"time_windows\":["
        "{\"start\":0,\"end\":10,\"multipler\":2}]}}");
    TEST("traffic_density.time_windows[] typo -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "time_windows[].multipler must fail, not silent window drop");
    remove(path);

    const char* map_path = _write_fixture("kun9_dup_map",
        "{\"roads\":[{\"id\":\"r0\",\"centerline\":[[0,0],[100,0]],"

        "\"lanes\":[{\"id\":\"r0.lane.1\","
        "\"direction\":1,\"index\":1,\"width\":3.5,"
        "\"centerline\":[[0,0],[100,0]],\"successors\":[]}],"
        "\"lanes\":[]}]}");
    char map_abs[256];
    snprintf(map_abs, sizeof(map_abs), "%s", map_path);
    char scen[1024];
    snprintf(scen, sizeof(scen),
             "{\"name\":\"dup\",\"duration_s\":10,\"map_file\":\"%s\","
             "\"ego\":{\"x\":0,\"y\":-1.75},\"actors\":[]}", map_abs);
    path = _write_fixture("dup_map_scen", scen);
    TEST("duplicate key inside map roads[] entry -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "roads[] duplicate lanes key must fail, not first-wins");
    remove(path);
    remove(map_abs);
    PASS();
}


/* ── ⑨ R5 负例（2026-12-18 两席 8.9/8.9 必须改）──────────────────
 * map 入口退化几何（可靠性 H1 亲跑：lanes [null]+零长 nodes 经
 * map_file 曾干净加载）、XY 投影（纯 z 折线）、双几何都验
 * （nodes 好+centerline 零长）、lane id 判重（同 road/跨 road/
 * 归一化）。map 短几何 stub 加载但 degraded，不干净。 */
static ScenarioConfig* _load_with_map(const char* tag, const char* map_json,
                                      char* map_abs, size_t map_cap) {
    const char* mp = _write_fixture(tag, map_json);
    snprintf(map_abs, map_cap, "%s", mp);
    char scen[1024];
    char stag[128];
    snprintf(stag, sizeof(stag), "%s_scen", tag);
    snprintf(scen, sizeof(scen),
             "{\"name\":\"r5\",\"duration_s\":10,\"map_file\":\"%s\","
             "\"ego\":{\"x\":0,\"y\":-1.75},\"actors\":[]}", map_abs);
    const char* path = _write_fixture(stag, scen);
    ScenarioConfig* sc = scenario_load(path);
    remove(path);
    return sc;
}

static void test_scenario_load_r5_hardening(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    char map_abs[256];

    TEST("map degenerate road (lanes [null], zero nodes) -> load fails");
    ScenarioConfig* sc = _load_with_map("kun9_r5_degen_map",
        "{\"roads\":[{\"id\":\"r1\",\"lanes\":[null],"
        "\"nodes\":[[0,0],[0,0]]}]}", map_abs, sizeof(map_abs));
    ASSERT(sc == NULL, "map entry must not be the unguarded twin");
    remove(map_abs);

    TEST("map short-geometry stub loads DEGRADED, not clean");
    sc = _load_with_map("kun9_r5_stub_map",
        "{\"roads\":[{\"id\":\"r1\",\"lanes\":[{\"id\":\"r1.lane.1\","
        "\"direction\":1,\"index\":1,\"width\":3.5,"
        "\"centerline\":[[0,0],[0,0]],\"successors\":[]}],"
        "\"centerline\":[[0,0],[0,0]]}]}", map_abs, sizeof(map_abs));
    ASSERT(sc != NULL, "junction stub should load degraded (stock OSM)");
    ASSERT(sc->load_degraded, "stub geometry must mark degraded");
    ASSERT(strstr(sc->load_degraded_reason, "degenerate/short") != NULL,
           "reason must name stub geometry: %s", sc->load_degraded_reason);
    scenario_free(sc);
    remove(map_abs);

    TEST("map duplicate lane id across roads -> load fails");
    sc = _load_with_map("kun9_r5_duplane_map",
        "{\"roads\":["
        "{\"id\":\"r1\",\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"dup.lane.1\",\"centerline\":[[0,0],[100,0]]}]},"
        "{\"id\":\"r2\",\"centerline\":[[100,0],[200,0]],\"lanes\":["
        "{\"id\":\"dup.lane.1\",\"centerline\":[[100,0],[200,0]]}]}]}",
        map_abs, sizeof(map_abs));
    ASSERT(sc == NULL, "global duplicate lane id must fail at loader");
    remove(map_abs);

    TEST("map malformed centerline (1 point) -> load fails");
    sc = _load_with_map("kun9_r5_badcl_map",
        "{\"roads\":[{\"id\":\"r1\",\"centerline\":[[0,0]],\"lanes\":["
        "{\"id\":\"r1.lane.1\",\"centerline\":[[0,0],[100,0]]}]}]}",
        map_abs, sizeof(map_abs));
    ASSERT(sc == NULL, "malformed map polyline must fail");
    remove(map_abs);

    const char* path = _write_fixture("z_only_edge",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"nodes\":[[0,0,0],[0,0,10]]}]},\"actors\":[]}");
    TEST("z-only polyline (XY zero) -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "pure-z polyline is not a road (downstream consumes XY)");
    remove(path);

    path = _write_fixture("dual_geom_edge",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"nodes\":[[0,0],[100,0]],"
        "\"centerline\":[[0,0],[0,0]]}]},\"actors\":[]}");
    TEST("good nodes + zero centerline -> load fails (both checked)");
    ASSERT(scenario_load(path) == NULL,
           "secondary geometry must not escape validation");
    remove(path);

    path = _write_fixture("dup_lane_edge",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"nodes\":[[0,0],[100,0]],"
        "\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"a\"},{\"id\":\"a\"}]}]},\"actors\":[]}");
    TEST("duplicate lane id in embedded edge -> load fails");
    ASSERT(scenario_load(path) == NULL, "duplicate lane id must fail");
    remove(path);

    path = _write_fixture("dup_lane_norm_edge",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"nodes\":[[0,0],[100,0]],"
        "\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":1},{\"id\":\"1\"}]}]},\"actors\":[]}");
    TEST("numeric lane id (router registers strings only) -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "canonical duplicate lane id must fail");
    remove(path);

    path = _write_fixture("lane_cl_zero_edge",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"nodes\":[[0,0],[100,0]],"
        "\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"a\",\"centerline\":[[0,0],[0,0]]}]}]},\"actors\":[]}");
    TEST("zero lane centerline in embedded edge -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "lane geometry downstream consumes must be validated");
    remove(path);
    PASS();
}


/* ── ⑨ R6（两席 8.9/8.9）：逐字段几何记账 + 消费契约 + 坐标量程 ──
 * R5 两席亲跑：map 双几何一短一长 degraded=0 干净加载；loader 放行
 * router/world 消费不了的形态（numeric lanes 只有 centerline、
 * numeric lane id、lane 无 centerline 且 road 无 centerline、只有
 * lane centerline 的 road）；1e308 坐标干净加载。 */
static void test_scenario_load_r6_hardening(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    char map_abs[256];
    ScenarioConfig* sc;

    TEST("map good nodes + zero centerline -> DEGRADED, not clean");
    sc = _load_with_map("kun9_r6_dual_map",
        "{\"roads\":[{\"id\":\"r1\",\"nodes\":[[0,0],[100,0]],"
        "\"centerline\":[[0,0],[0,0]],\"lanes\":["
        "{\"id\":\"r1.lane.1\",\"centerline\":[[0,0],[100,0]]}]}]}",
        map_abs, sizeof(map_abs));
    ASSERT(sc != NULL, "map stub sibling should load degraded");
    ASSERT(sc->load_degraded,
           "short sibling polyline must not be masked by long one");
    ASSERT(strstr(sc->load_degraded_reason, "1 short road polyline") != NULL,
           "reason must count per-field: %s", sc->load_degraded_reason);
    scenario_free(sc);
    remove(map_abs);

    TEST("map zero nodes + good centerline -> DEGRADED, not clean");
    sc = _load_with_map("kun9_r6_dual2_map",
        "{\"roads\":[{\"id\":\"r1\",\"nodes\":[[0,0],[0,0]],"
        "\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"r1.lane.1\",\"centerline\":[[0,0],[100,0]]}]}]}",
        map_abs, sizeof(map_abs));
    ASSERT(sc != NULL && sc->load_degraded,
           "zero nodes (world prefers nodes) must degrade");
    scenario_free(sc);
    remove(map_abs);

    TEST("map length_m-only road -> degraded, reason not stub-mislabeled");
    sc = _load_with_map("kun9_r6_decl_map",
        "{\"roads\":[{\"id\":\"r1\",\"lanes\":2,\"length_m\":100}]}",
        map_abs, sizeof(map_abs));
    ASSERT(sc != NULL && sc->load_degraded,
           "declared-only map road must degrade");
    ASSERT(strstr(sc->load_degraded_reason,
                  "1 declared-only") != NULL &&
           strstr(sc->load_degraded_reason,
                  "0 short road polyline") != NULL,
           "reason must split declared vs stub: %s",
           sc->load_degraded_reason);
    scenario_free(sc);
    remove(map_abs);

    TEST("map numeric lanes + centerline only -> nodes synthesized");
    sc = _load_with_map("kun9_r6_numlanes_map",
        "{\"roads\":[{\"id\":\"r1\",\"lanes\":2,"
        "\"centerline\":[[0,0],[100,0]]}]}",
        map_abs, sizeof(map_abs));
    /* candidate-path warn degrades every _load_with_map fixture; the
     * geometry itself must not add a degenerate/short reason. */
    ASSERT(sc != NULL &&
           strstr(sc->load_degraded_reason, "degenerate") == NULL,
           "map numeric lanes + centerline is consumable via injection");
    ASSERT(sc->road_network_json &&
           strstr(sc->road_network_json, "\"nodes\"") != NULL,
           "injection must synthesize nodes for router synth lanes");
    scenario_free(sc);
    remove(map_abs);

    TEST("map numeric lane id -> load fails");
    sc = _load_with_map("kun9_r6_numlaneid_map",
        "{\"roads\":[{\"id\":\"r1\",\"centerline\":[[0,0],[100,0]],"
        "\"lanes\":[{\"id\":1,\"centerline\":[[0,0],[100,0]]}]}]}",
        map_abs, sizeof(map_abs));
    ASSERT(sc == NULL, "router registers string lane ids only");
    remove(map_abs);

    TEST("map lane w/o centerline + road w/o centerline -> load fails");
    sc = _load_with_map("kun9_r6_lanenocl_map",
        "{\"roads\":[{\"id\":\"r1\",\"nodes\":[[0,0],[100,0]],"
        "\"lanes\":[{\"id\":\"r1.lane.1\"}]}]}",
        map_abs, sizeof(map_abs));
    ASSERT(sc == NULL,
           "router fallback missing = zero-length lane at origin");
    remove(map_abs);

    TEST("map lane-centerline-only road (world drops) -> load fails");
    sc = _load_with_map("kun9_r6_laneonly_map",
        "{\"roads\":[{\"id\":\"r1\",\"lanes\":["
        "{\"id\":\"r1.lane.1\",\"centerline\":[[0,0],[100,0]]}]}]}",
        map_abs, sizeof(map_abs));
    ASSERT(sc == NULL, "world_engine reads nodes/centerline only");
    remove(map_abs);

    const char* path = _write_fixture("numlanes_cl_only",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"centerline\":[[0,0],[100,0]]}]},"
        "\"actors\":[]}");
    TEST("embedded numeric lanes + centerline only -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "router synth lanes need nodes endpoints, no injection here");
    remove(path);

    path = _write_fixture("laneonly_edge",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":[{\"id\":\"a\","
        "\"centerline\":[[0,0],[100,0]]}]}]},\"actors\":[]}");
    TEST("embedded lane-centerline-only edge -> load fails");
    ASSERT(scenario_load(path) == NULL, "world drops lane-only edge");
    remove(path);

    path = _write_fixture("dup_lane_cross_edge",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"dup\",\"centerline\":[[0,0],[100,0]]}]},"
        "{\"id\":1,\"centerline\":[[100,0],[200,0]],\"lanes\":["
        "{\"id\":\"dup\",\"centerline\":[[100,0],[200,0]]}]}]},"
        "\"actors\":[]}");
    TEST("embedded duplicate lane id across edges -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "lane ids are global in the router graph");
    remove(path);

    path = _write_fixture("huge_coord_edge",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"nodes\":[[0,0],[1e308,1e308]]}]},"
        "\"actors\":[]}");
    TEST("1e308 coordinate -> load fails (magnitude cap)");
    ASSERT(scenario_load(path) == NULL,
           "finite is not enough: coordinate magnitude must be capped");
    remove(path);

    sc = _load_with_map("kun9_r6_huge_map",
        "{\"roads\":[{\"id\":\"r1\",\"lanes\":2,"
        "\"nodes\":[[0,0],[1e308,1e308]]}]}",
        map_abs, sizeof(map_abs));
    TEST("map 1e308 coordinate -> load fails");
    ASSERT(sc == NULL, "map entry same magnitude cap");
    remove(map_abs);

    path = _write_fixture("huge_z_edge",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"nodes\":[[0,0,0],[100,0,1e6]]}]},"
        "\"actors\":[]}");
    TEST("1e6 z coordinate -> load fails");
    ASSERT(scenario_load(path) == NULL, "z magnitude capped too");
    remove(path);
    PASS();
}


/* ── ⑨ R7（两席 8.9/8.9，架构 H1 整数 UB）──────────────────────
 * lane_count/legacy_id/lane index/edge id 量级强转 UB、id 量程、
 * 端点退化总长帽、下限、几何跨字段不一致、连通性第一刀
 * （successor 悬空、route chain 无 successor 相连）。 */
static void test_scenario_load_r7_hardening(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    char map_abs[256];
    ScenarioConfig* sc;
    const char* path;

    path = _write_fixture("r7_lane_count_huge",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"lane_count\":1e308,"
        "\"nodes\":[[0,0],[100,0]]}]},\"actors\":[]}");
    TEST("lane_count=1e308 -> load fails, no cast UB");
    ASSERT(scenario_load(path) == NULL, "huge lane_count must fail");
    remove(path);

    path = _write_fixture("r7_edge_id_huge",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":1e12,\"lanes\":2,\"nodes\":[[0,0],[100,0]]}]},"
        "\"actors\":[]}");
    TEST("edge id=1e12 (out of int range) -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "numeric edge id consumed as int downstream");
    remove(path);

    sc = _load_with_map("kun9_r7_legacy_map",
        "{\"roads\":[{\"id\":\"r1\",\"legacy_id\":1e308,\"lanes\":2,"
        "\"nodes\":[[0,0],[100,0]]}]}", map_abs, sizeof(map_abs));
    TEST("map legacy_id=1e308 -> load fails");
    ASSERT(sc == NULL, "legacy_id injection cast must be range-checked");
    remove(map_abs);

    sc = _load_with_map("kun9_r7_index_map",
        "{\"roads\":[{\"id\":\"r1\",\"centerline\":[[0,0],[100,0]],"
        "\"lanes\":[{\"id\":\"r1.lane.1\",\"index\":1e308,\"direction\":1,"
        "\"centerline\":[[0,0],[100,0]],\"successors\":[]}]}]}",
        map_abs, sizeof(map_abs));
    TEST("map lane index=1e308 -> load fails");
    ASSERT(sc == NULL, "lane index consumed as int in router");
    remove(map_abs);

    sc = _load_with_map("kun9_r7_dir_map",
        "{\"roads\":[{\"id\":\"r1\",\"centerline\":[[0,0],[100,0]],"
        "\"lanes\":[{\"id\":\"r1.lane.1\",\"index\":1,\"direction\":\"x\","
        "\"centerline\":[[0,0],[100,0]],\"successors\":[123]}]}]}",
        map_abs, sizeof(map_abs));
    TEST("map lane direction string / numeric successor -> load fails");
    ASSERT(sc == NULL, "lane field types are part of the contract");
    remove(map_abs);

    path = _write_fixture("r7_tiny_width",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"lane_width\":0.001,\"speed_limit\":1e-9,"
        "\"nodes\":[[0,0],[100,0]]}]},\"actors\":[]}");
    TEST("lane_width/speed_limit below silent-replace floor -> fails");
    ASSERT(scenario_load(path) == NULL,
           "declared vs consumed value must not fork silently");
    remove(path);

    path = _write_fixture("r7_huge_polyline",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"nodes\":[[1000000,0],[-1000000,0],"
        "[1000000,0],[-1000000,0]]}]},\"actors\":[]}");
    TEST("polyline total length over cap -> load fails");
    ASSERT(scenario_load(path) == NULL, "total length capped like length_m");
    remove(path);

    path = _write_fixture("r7_far_geometry",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"nodes\":[[0,0],[100,0]],"
        "\"centerline\":[[10000,0],[10100,0]],\"lanes\":["
        "{\"id\":\"a\",\"centerline\":[[20000,0],[20100,0]]}]}]},"
        "\"actors\":[]}");
    TEST("sibling geometry 10km apart -> DEGRADED, not clean");
    sc = scenario_load(path);
    ASSERT(sc != NULL && sc->load_degraded,
           "cross-field geometry inconsistency must degrade");
    ASSERT(strstr(sc->load_degraded_reason, "inconsistency") != NULL,
           "reason must name inconsistency: %s", sc->load_degraded_reason);
    scenario_free(sc);
    remove(path);

    path = _write_fixture("r7_declared_mismatch",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"length_m\":0.001,"
        "\"nodes\":[[0,0],[100,0]]}]},\"actors\":[]}");
    TEST("length_m inconsistent with polyline -> DEGRADED");
    sc = scenario_load(path);
    ASSERT(sc != NULL && sc->load_degraded,
           "declared length fork must degrade");
    scenario_free(sc);
    remove(path);

    sc = _load_with_map("kun9_r7_dangling_map",
        "{\"roads\":[{\"id\":\"r1\",\"centerline\":[[0,0],[100,0]],"
        "\"lanes\":[{\"id\":\"r1.lane.1\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[100,0]],"
        "\"successors\":[\"ghost.lane.1\"]}]}]}",
        map_abs, sizeof(map_abs));
    TEST("map dangling lane successor -> load fails");
    ASSERT(sc == NULL, "successor must resolve inside the full map");
    remove(map_abs);

    path = _write_fixture("r7_dangling_embedded",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"a\",\"centerline\":[[0,0],[100,0]],"
        "\"successors\":[\"ghost\"]}]}]},\"actors\":[]}");
    TEST("embedded dangling lane successor -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "embedded successor must resolve in-network");
    remove(path);

    path = _write_fixture("r7_chain_gap",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{"
        "\"route_chain\":[0,1],\"edges\":["
        "{\"id\":0,\"lanes\":2,\"nodes\":[[0,0],[100,0]]},"
        "{\"id\":1,\"lanes\":2,\"nodes\":[[10000,0],[10100,0]]}]},"
        "\"actors\":[]}");
    TEST("embedded route_chain 9.9km endpoint gap -> DEGRADED");
    sc = scenario_load(path);
    ASSERT(sc != NULL && sc->load_degraded,
           "disconnected chain must not load clean");
    ASSERT(strstr(sc->load_degraded_reason, "endpoint gap") != NULL,
           "reason must name chain gap: %s", sc->load_degraded_reason);
    scenario_free(sc);
    remove(path);

    /* Mid-span chain (viaduct through mainline): ego drives only
     * s0..s1 of edge 1; connectivity judged on span endpoints
     * (10m beside gaps), not the mainline ends ~1km away. */
    path = _write_fixture("span_chain_mid",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{"
        "\"route_chain\":[0,{\"id\":1,\"s0\":1000,\"s1\":1100},2],"
        "\"edges\":["
        "{\"id\":0,\"lanes\":2,\"nodes\":[[0,-10],[100,-10]]},"
        "{\"id\":1,\"lanes\":8,\"nodes\":[[-900,0],[1100,0]]},"
        "{\"id\":2,\"lanes\":2,\"nodes\":[[200,-10],[300,-10]]}]},"
        "\"actors\":[]}");
    TEST("embedded mid-span route_chain loads clean");
    sc = scenario_load(path);
    ASSERT(sc != NULL && !sc->load_degraded,
           "span endpoints beside ramps must not degrade, reason=%s",
           sc ? sc->load_degraded_reason : "(null)");
    scenario_free(sc);
    remove(path);

    path = _write_fixture("span_chain_bad",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{"
        "\"route_chain\":[{\"id\":1,\"s0\":1100,\"s1\":1000}],"
        "\"edges\":[{\"id\":1,\"lanes\":8,\"nodes\":[[-900,0],[1100,0]]}]},"
        "\"actors\":[]}");
    TEST("route_chain span s1<=s0 -> load fails");
    ASSERT(scenario_load(path) == NULL, "empty span must fail");
    remove(path);

    path = _write_fixture("span_chain_unknown",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{"
        "\"route_chain\":[{\"id\":99,\"s0\":0,\"s1\":10}],"
        "\"edges\":[{\"id\":1,\"lanes\":8,\"nodes\":[[-900,0],[1100,0]]}]},"
        "\"actors\":[]}");
    TEST("route_chain span unknown edge -> load fails");
    ASSERT(scenario_load(path) == NULL, "dangling span reference must fail");
    remove(path);

    /* Map route chain with no successor link between consecutive
     * roads: declared route the router cannot traverse. */
    {
        const char* mp = _write_fixture("kun9_r7_chain_map",
            "{\"roads\":["
            "{\"id\":\"r0\",\"centerline\":[[0,0],[100,0]],\"lanes\":["
            "{\"id\":\"r0.lane.1\",\"index\":1,\"direction\":1,"
            "\"centerline\":[[0,0],[100,0]],\"successors\":[]}]},"
            "{\"id\":\"r1\",\"centerline\":[[100,0],[200,0]],\"lanes\":["
            "{\"id\":\"r1.lane.1\",\"index\":1,\"direction\":1,"
            "\"centerline\":[[100,0],[200,0]],\"successors\":[]}]}]}");
        char mabs[256], rabs[256], scen[1200];
        snprintf(mabs, sizeof(mabs), "%s", mp);
        const char* rp = _write_fixture("kun9_r7_chain_routes",
            "{\"routes\":[{\"id\":\"main\",\"road_chain\":[\"r0\",\"r1\"]}]}");
        snprintf(rabs, sizeof(rabs), "%s", rp);
        snprintf(scen, sizeof(scen),
                 "{\"name\":\"r7chain\",\"duration_s\":10,"
                 "\"map_file\":\"%s\",\"route_file\":\"%s\","
                 "\"route_id\":\"main\","
                 "\"ego\":{\"x\":0,\"y\":0},\"actors\":[]}", mabs, rabs);
        path = _write_fixture("r7_chain_scen", scen);
        TEST("map route_chain without successor link -> load fails");
        ASSERT(scenario_load(path) == NULL,
               "disconnected declared route must fail");
        remove(path);
        remove(mabs);
        remove(rabs);
    }

    /* Parse-stage integer fields: huge actor id degrades + defaults,
     * never UB, never silently truncates. */
    path = _write_fixture("r7_actor_id_huge",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":["
        "{\"id\":1e308,\"type\":\"car\",\"x\":10,\"y\":0}]}");
    TEST("actor id=1e308 -> loads DEGRADED with default id");
    sc = scenario_load(path);
    ASSERT(sc != NULL && sc->load_degraded,
           "out-of-range parse int must degrade visibly");
    ASSERT(sc->actor_count == 1 && sc->actors[0].id == 0,
           "default id kept, got %d", sc->actors[0].id);
    scenario_free(sc);
    remove(path);
    PASS();
}


/* ── ⑨ R8（两席 8.8/8.8）──────────────────────────────────────
 * 别名 successor 口径统一（架构 H1）、random_seed 强转 UB
 * （可靠性 H1）、density 数值面（两席 G1/G2）、lane
 * length_m/speed_limit、方向链接/自环/index 判重、尾随空格 id。 */
static void test_scenario_load_r8_hardening(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    ScenarioConfig* sc;
    const char* path;

    /* Alias successor: lane "001" -> successor "2" -> lane "002"
     * is one id equivalence in loader AND router (arch H1). */
    path = _write_fixture("r8_alias_embedded",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{"
        "\"route_chain\":[0,1],\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"001\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[100,0]],\"successors\":[\"2\"]}]},"
        "{\"id\":1,\"centerline\":[[100,0],[200,0]],\"lanes\":["
        "{\"id\":\"002\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[100,0],[200,0]],\"successors\":[]}]}]},"
        "\"actors\":[]}");
    TEST("alias successor 001->\"2\"->002 loads clean");
    sc = scenario_load(path);
    ASSERT(sc != NULL && !sc->load_degraded,
           "alias successor must resolve, reason=%s",
           sc ? sc->load_degraded_reason : "(null)");
    scenario_free(sc);
    remove(path);

    path = _write_fixture("r8_selfloop",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"a\",\"centerline\":[[0,0],[100,0]],"
        "\"successors\":[\"a\"]}]}]},\"actors\":[]}");
    TEST("self-loop successor -> load fails");
    ASSERT(scenario_load(path) == NULL, "self-loop is not connectivity");
    remove(path);

    path = _write_fixture("r8_trailing_space_id",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":7,\"lanes\":2,\"nodes\":[[0,0],[100,0]]},"
        "{\"id\":\"7 \",\"lanes\":2,\"nodes\":[[100,0],[200,0]]}]},"
        "\"actors\":[]}");
    TEST("edge id \"7 \" padded -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "padded id must not escape duplicate detection");
    remove(path);

    path = _write_fixture("r8_lane_length_m",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[10,0]],\"lanes\":["
        "{\"id\":\"a\",\"centerline\":[[0,0],[10,0]],"
        "\"length_m\":999999,\"speed_limit\":0.1}]}]},\"actors\":[]}");
    TEST("lane length_m=999999 vs 10m centerline -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "lane declared length fork must fail (router cost)");
    remove(path);

    path = _write_fixture("r8_lane_speed",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"a\",\"centerline\":[[0,0],[100,0]],"
        "\"speed_limit\":0.001}]}]},\"actors\":[]}");
    TEST("lane speed_limit below floor -> load fails");
    ASSERT(scenario_load(path) == NULL, "lane speed same contract as edge");
    remove(path);

    path = _write_fixture("r8_index_dir_dup",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"a\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[100,0]]},"
        "{\"id\":\"b\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,3.5],[100,3.5]]}]}]},\"actors\":[]}");
    TEST("same index+direction lanes in one edge -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "indistinguishable lanes must fail");
    remove(path);

    path = _write_fixture("r8_curvature_total",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"lanes\":2,\"curvature_profile\":"
        "[{\"arc\":600000},{\"arc\":600000}]}]},\"actors\":[]}");
    TEST("curvature arc total over length cap -> load fails");
    ASSERT(scenario_load(path) == NULL, "arc total capped like length_m");
    remove(path);

    /* random_seed: huge/negative/fractional degrade + default 42,
     * never cast UB, never clean (reliability H1). */
    const char* seed_forms[] = {"1e308", "-1.5", "1.5", "4294967296"};
    for (int i = 0; i < 4; i++) {
        char body[256];
        snprintf(body, sizeof(body),
                 "{\"name\":\"x\",\"duration_s\":10,"
                 "\"random_seed\":%s,\"actors\":[]}", seed_forms[i]);
        path = _write_fixture("r8_seed_bad", body);
        TEST("random_seed out of range -> DEGRADED seed=42");
        sc = scenario_load(path);
        ASSERT(sc != NULL && sc->load_degraded && sc->random_seed == 42u,
               "seed %s must degrade to 42, got degraded=%d seed=%u",
               seed_forms[i], sc ? (int)sc->load_degraded : -1,
               sc ? sc->random_seed : 0u);
        scenario_free(sc);
        remove(path);
    }
    path = _write_fixture("r8_seed_ok",
        "{\"name\":\"x\",\"duration_s\":10,\"random_seed\":20261108,"
        "\"actors\":[]}");
    TEST("random_seed valid -> clean, value kept");
    sc = scenario_load(path);
    ASSERT(sc != NULL && !sc->load_degraded &&
           sc->random_seed == 20261108u, "valid seed must load clean");
    scenario_free(sc);
    remove(path);

    /* Density numerics: 1e308 everywhere degrades + defaults,
     * fractions do not truncate silently (both seats). */
    path = _write_fixture("r8_density_huge",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":[],"
        "\"traffic_density\":{\"cars_per_km\":1e308,"
        "\"max_npcs\":1e308,\"random_seed_offset\":1e308,"
        "\"spawn_jitter_m\":1e308,\"npc_speed_mps\":1e308,"
        "\"pedestrian_ratio\":2.5}}");
    TEST("traffic_density 1e308 fields -> DEGRADED with defaults");
    sc = scenario_load(path);
    ASSERT(sc != NULL && sc->load_degraded, "density overflow must degrade");
    ASSERT(sc->traffic_density.cars_per_km == 0 &&
           sc->traffic_density.max_npcs == 50 &&
           sc->traffic_density.random_seed_offset == 0 &&
           sc->traffic_density.spawn_jitter_m == 2.0 &&
           sc->traffic_density.npc_speed_mps == 0.0 &&
           sc->traffic_density.pedestrian_ratio == 0.0,
           "defaults kept, got cars=%d max=%d off=%d jitter=%.1f",
           sc->traffic_density.cars_per_km, sc->traffic_density.max_npcs,
           sc->traffic_density.random_seed_offset,
           sc->traffic_density.spawn_jitter_m);
    scenario_free(sc);
    remove(path);

    path = _write_fixture("r8_density_fraction",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":[],"
        "\"traffic_density\":{\"cars_per_km\":1.9,\"max_npcs\":2.9,"
        "\"random_seed_offset\":3.9}}");
    TEST("traffic_density fractional ints -> DEGRADED, no truncation");
    sc = scenario_load(path);
    ASSERT(sc != NULL && sc->load_degraded &&
           sc->traffic_density.cars_per_km == 0 &&
           sc->traffic_density.max_npcs == 50,
           "fractions must not truncate to 1/2/3 cleanly");
    scenario_free(sc);
    remove(path);

    path = _write_fixture("r8_density_ok",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":[],"
        "\"traffic_density\":{\"cars_per_km\":50,\"max_npcs\":0,"
        "\"random_seed_offset\":3,\"spawn_jitter_m\":8.0,"
        "\"npc_speed_mps\":3.0,\"pedestrian_ratio\":0.3}}");
    TEST("traffic_density stock-range values -> clean");
    sc = scenario_load(path);
    ASSERT(sc != NULL && !sc->load_degraded &&
           sc->traffic_density.cars_per_km == 50 &&
           sc->traffic_density.max_npcs == 0,
           "stock density values must load clean, reason=%s",
           sc ? sc->load_degraded_reason : "(null)");
    scenario_free(sc);
    remove(path);

    /* Actor id default collision: huge id defaults to position. */
    path = _write_fixture("r8_actor_id_collision",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":["
        "{\"id\":0,\"type\":\"car\",\"x\":0,\"y\":0},"
        "{\"id\":1e308,\"type\":\"car\",\"x\":10,\"y\":0}]}");
    TEST("huge actor id defaults to position, no id=0 collision");
    sc = scenario_load(path);
    ASSERT(sc != NULL && sc->load_degraded && sc->actor_count == 2 &&
           sc->actors[0].id == 0 && sc->actors[1].id == 1,
           "ids must be 0/1, got %d/%d",
           sc ? sc->actors[0].id : -1, sc ? sc->actors[1].id : -1);
    scenario_free(sc);
    remove(path);

    /* Map route chain: alias link counts, reverse-only does not. */
    {
        const char* mp = _write_fixture("kun9_r8_alias_map",
            "{\"roads\":["
            "{\"id\":\"r0\",\"centerline\":[[0,0],[100,0]],\"lanes\":["
            "{\"id\":\"001\",\"index\":1,\"direction\":1,"
            "\"centerline\":[[0,0],[100,0]],\"successors\":[\"2\"]}]},"
            "{\"id\":\"r1\",\"centerline\":[[100,0],[200,0]],\"lanes\":["
            "{\"id\":\"002\",\"index\":1,\"direction\":1,"
            "\"centerline\":[[100,0],[200,0]],\"successors\":[]}]}]}");
        char mabs[256], rabs[256], scen[1200];
        snprintf(mabs, sizeof(mabs), "%s", mp);
        const char* rp = _write_fixture("kun9_r8_alias_routes",
            "{\"routes\":[{\"id\":\"main\","
            "\"road_chain\":[\"r0\",\"r1\"]}]}");
        snprintf(rabs, sizeof(rabs), "%s", rp);
        snprintf(scen, sizeof(scen),
                 "{\"name\":\"r8alias\",\"duration_s\":10,"
                 "\"map_file\":\"%s\",\"route_file\":\"%s\","
                 "\"route_id\":\"main\","
                 "\"ego\":{\"x\":0,\"y\":0},\"actors\":[]}", mabs, rabs);
        path = _write_fixture("r8_alias_scen", scen);
        TEST("map route_chain alias successor link -> loads");
        sc = scenario_load(path);
        ASSERT(sc != NULL,
               "alias link must count as linked in chain check");
        scenario_free(sc);
        remove(path);
        remove(mabs);
        remove(rabs);
    }
    {
        const char* mp = _write_fixture("kun9_r8_rev_map",
            "{\"roads\":["
            "{\"id\":\"r0\",\"centerline\":[[0,0],[100,0]],\"lanes\":["
            "{\"id\":\"r0.lane.101\",\"index\":1,\"direction\":-1,"
            "\"centerline\":[[100,0],[0,0]],"
            "\"successors\":[\"r1.lane.1\"]}]},"
            "{\"id\":\"r1\",\"centerline\":[[100,0],[200,0]],\"lanes\":["
            "{\"id\":\"r1.lane.1\",\"index\":1,\"direction\":1,"
            "\"centerline\":[[100,0],[200,0]],\"successors\":[]}]}]}");
        char mabs[256], rabs[256], scen[1200];
        snprintf(mabs, sizeof(mabs), "%s", mp);
        const char* rp = _write_fixture("kun9_r8_rev_routes",
            "{\"routes\":[{\"id\":\"main\","
            "\"road_chain\":[\"r0\",\"r1\"]}]}");
        snprintf(rabs, sizeof(rabs), "%s", rp);
        snprintf(scen, sizeof(scen),
                 "{\"name\":\"r8rev\",\"duration_s\":10,"
                 "\"map_file\":\"%s\",\"route_file\":\"%s\","
                 "\"route_id\":\"main\","
                 "\"ego\":{\"x\":0,\"y\":0},\"actors\":[]}", mabs, rabs);
        path = _write_fixture("r8_rev_scen", scen);
        TEST("map route_chain reverse-lane-only link -> load fails");
        ASSERT(scenario_load(path) == NULL,
               "forward route needs a forward lane link");
        remove(path);
        remove(mabs);
        remove(rabs);
    }
    PASS();
}


/* ── ⑨ R9（两席 8.8/8.9）──────────────────────────────────────
 * lane length_m 无 centerline/stub 劫持（架构 H1）、actor id
 * 默认碰撞（两席 G1/G2）、density 窗量程（架构 G1）、id 拼写
 * （两席 G3）、index 缺席判重（架构 G4）、landmarks 条目校验。 */
static void test_scenario_load_r9_hardening(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    ScenarioConfig* sc;
    const char* path;

    path = _write_fixture("r9_lane_len_nocl",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[10,0]],\"lanes\":["
        "{\"id\":\"a\",\"index\":1,\"direction\":1,"
        "\"length_m\":999999}]}]},\"actors\":[]}");
    TEST("lane length_m=999999 no centerline -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "declared length must match edge centerline fallback");
    remove(path);

    path = _write_fixture("r9_lane_len_nocl_ok",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[10,0]],\"lanes\":["
        "{\"id\":\"a\",\"index\":1,\"direction\":1,"
        "\"length_m\":10}]}]},\"actors\":[]}");
    TEST("lane length_m matches edge centerline -> loads");
    sc = scenario_load(path);
    ASSERT(sc != NULL, "consistent declared length must load");
    scenario_free(sc);
    remove(path);

    path = _write_fixture("r9_lane_len_stub",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[10,0]],\"lanes\":["
        "{\"id\":\"a\",\"index\":1,\"direction\":1,"
        "\"centerline\":[[0,0],[0.3,0]],\"length_m\":999999}]}]},"
        "\"actors\":[]}");
    TEST("lane length_m=999999 stub centerline -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "stub reference must not skip ratio check");
    remove(path);

    path = _write_fixture("r9_actor_default_collision",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":["
        "{\"id\":1,\"type\":\"car\",\"x\":0,\"y\":0},"
        "{\"type\":\"car\",\"x\":10,\"y\":0}]}");
    TEST("actor [{id:1},{no id}] -> unique ids, clean");
    sc = scenario_load(path);
    ASSERT(sc != NULL && !sc->load_degraded && sc->actor_count == 2 &&
           sc->actors[0].id == 1 && sc->actors[1].id == 0,
           "ids must be 1/0 clean, got %d/%d degraded=%d",
           sc ? sc->actors[0].id : -9, sc ? sc->actors[1].id : -9,
           sc ? (int)sc->load_degraded : -1);
    scenario_free(sc);
    remove(path);

    path = _write_fixture("r9_actor_default_collision2",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":["
        "{\"type\":\"car\",\"x\":0,\"y\":0},"
        "{\"id\":0,\"type\":\"car\",\"x\":10,\"y\":0}]}");
    TEST("actor [{no id},{id:0}] -> unique ids, clean");
    sc = scenario_load(path);
    ASSERT(sc != NULL && !sc->load_degraded && sc->actor_count == 2 &&
           sc->actors[0].id == 1 && sc->actors[1].id == 0,
           "ids must be 1/0 clean, got %d/%d",
           sc ? sc->actors[0].id : -9, sc ? sc->actors[1].id : -9);
    scenario_free(sc);
    remove(path);

    path = _write_fixture("r9_actor_dup_id",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":["
        "{\"id\":5,\"type\":\"car\",\"x\":0,\"y\":0},"
        "{\"id\":5,\"type\":\"car\",\"x\":10,\"y\":0}]}");
    TEST("actor explicit duplicate id -> DEGRADED, reassigned");
    sc = scenario_load(path);
    ASSERT(sc != NULL && sc->load_degraded && sc->actor_count == 2 &&
           sc->actors[0].id == 5 && sc->actors[1].id != 5,
           "duplicate identity must degrade+reassign, got %d/%d",
           sc ? sc->actors[0].id : -9, sc ? sc->actors[1].id : -9);
    scenario_free(sc);
    remove(path);

    path = _write_fixture("r9_density_window_huge",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":[],"
        "\"traffic_density\":{\"time_windows\":["
        "{\"start\":0,\"end\":10,\"multiplier\":1e308}]}}");
    TEST("density window multiplier=1e308 -> skipped DEGRADED");
    sc = scenario_load(path);
    ASSERT(sc != NULL && sc->load_degraded &&
           sc->traffic_density.time_window_count == 0,
           "huge multiplier must not load clean");
    scenario_free(sc);
    remove(path);

    path = _write_fixture("r9_density_window_ok",
        "{\"name\":\"x\",\"duration_s\":10,\"actors\":[],"
        "\"traffic_density\":{\"time_windows\":["
        "{\"start\":0,\"end\":10,\"multiplier\":2.0}]}}");
    TEST("density window multiplier=2 -> clean");
    sc = scenario_load(path);
    ASSERT(sc != NULL && !sc->load_degraded &&
           sc->traffic_density.time_window_count == 1,
           "stock multiplier must load clean, reason=%s",
           sc ? sc->load_degraded_reason : "(null)");
    scenario_free(sc);
    remove(path);

    const char* bad_ids[] = {" 7", "+1", "-0", "7\n"};
    for (int i = 0; i < 4; i++) {
        char body[512];
        snprintf(body, sizeof(body),
                 "{\"name\":\"x\",\"duration_s\":10,\"road_network\":"
                 "{\"edges\":[{\"id\":\"%s\",\"lanes\":2,"
                 "\"nodes\":[[0,0],[100,0]]}]},\"actors\":[]}",
                 bad_ids[i]);
        path = _write_fixture("r9_bad_id_spelling", body);
        TEST("padded/signed edge id spelling -> load fails");
        ASSERT(scenario_load(path) == NULL,
               "id spelling %d must reject, not canonicalize", i);
        remove(path);
    }

    path = _write_fixture("r9_index_absent_dup",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"a\",\"index\":2,\"direction\":1,"
        "\"centerline\":[[0,0],[100,0]]},"
        "{\"id\":\"b\",\"direction\":1,"
        "\"centerline\":[[0,3.5],[100,3.5]]}]}]},\"actors\":[]}");
    TEST("explicit index=2 + absent index (default 2) -> fails");
    ASSERT(scenario_load(path) == NULL,
           "absent index defaults to position+1 and dedups");
    remove(path);

    path = _write_fixture("r9_index_absent_ok",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"centerline\":[[0,0],[100,0]],\"lanes\":["
        "{\"id\":\"a\",\"direction\":1,"
        "\"centerline\":[[0,0],[100,0]]},"
        "{\"id\":\"b\",\"direction\":1,"
        "\"centerline\":[[0,3.5],[100,3.5]]}]}]},\"actors\":[]}");
    TEST("both index absent -> defaults 1/2 load");
    sc = scenario_load(path);
    ASSERT(sc != NULL, "absent index defaults must load");
    scenario_free(sc);
    remove(path);

    /* Landmarks garbage within cap: none injected, degraded. */
    {
        const char* mp = _write_fixture("kun9_r9_lm_map",
            "{\"roads\":[{\"id\":\"r0\","
            "\"centerline\":[[0,0],[100,0]],\"lanes\":["
            "{\"id\":\"r0.lane.1\",\"index\":1,\"direction\":1,"
            "\"centerline\":[[0,0],[100,0]],\"successors\":[]}]}],"
            "\"landmarks\":{\"traffic_lights\":["
            "{\"id\":0,\"x\":1e308,\"green_s\":10}]}}");
        char mabs[256], scen[1024];
        snprintf(mabs, sizeof(mabs), "%s", mp);
        snprintf(scen, sizeof(scen),
                 "{\"name\":\"r9lm\",\"duration_s\":10,"
                 "\"map_file\":\"%s\",\"ego\":{\"x\":0,\"y\":0},"
                 "\"actors\":[]}", mabs);
        path = _write_fixture("r9_lm_scen", scen);
        TEST("landmarks invalid entry -> none injected DEGRADED");
        sc = scenario_load(path);
        ASSERT(sc != NULL && sc->load_degraded &&
               sc->traffic_light_count == 0,
               "garbage landmark must not inject, count=%d",
               sc ? sc->traffic_light_count : -1);
        scenario_free(sc);
        remove(path);
        remove(mabs);
    }
    PASS();
}


/* ── ⑨ R10（两席 8.9/8.9）─────────────────────────────────────
 * router/loader length_m 参考量单源（两席 G1）、landmarks 三组
 * 条目校验+id（两席 G2）、id 内部控制字符（可靠性 G3）。 */
static void test_scenario_load_r10_hardening(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    ScenarioConfig* sc;
    const char* path;

    /* nodes 1010m + edge centerline 10m + lane no cl +
     * length_m=1010: reference is edge centerline (router
     * fallback), nodes must not launder the declared length. */
    path = _write_fixture("r10_len_nodes_launder",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":0,\"nodes\":[[0,0],[1010,0]],"
        "\"centerline\":[[0,0],[10,0]],\"lanes\":["
        "{\"id\":\"a\",\"index\":1,\"direction\":1,"
        "\"length_m\":1010}]}]},\"actors\":[]}");
    TEST("length_m=1010 vs edge cl 10 (nodes 1010) -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "nodes must not launder declared length past edge cl");
    remove(path);

    /* Internal newline id: second spelling of 7. Internal plain
     * space (stock Munich) stays legal. */
    path = _write_fixture("r10_id_internal_newline",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":\"7\\n8\",\"lanes\":2,\"nodes\":[[0,0],[100,0]]}]},"
        "\"actors\":[]}");
    TEST("edge id with internal newline -> load fails");
    ASSERT(scenario_load(path) == NULL,
           "internal control char id must reject");
    remove(path);

    path = _write_fixture("r10_id_internal_space",
        "{\"name\":\"x\",\"duration_s\":10,\"road_network\":{\"edges\":["
        "{\"id\":\"7 8\",\"lanes\":2,\"nodes\":[[0,0],[100,0]]}]},"
        "\"actors\":[]}");
    TEST("edge id with internal plain space -> loads");
    sc = scenario_load(path);
    ASSERT(sc != NULL, "stock internal-space ids must load");
    scenario_free(sc);
    remove(path);

    /* Landmarks: stub lane + 100m edge + length_m=100 loads via
     * map (stub degraded, not strict); garbage stop/construction
     * groups inject none; duplicate traffic id injects none;
     * valid stop+construction inject but degraded unbound. */
    {
        const char* mp = _write_fixture("kun9_r10_lm_map",
            "{\"roads\":[{\"id\":\"r0\","
            "\"centerline\":[[0,0],[100,0]],\"lanes\":["
            "{\"id\":\"r0.lane.1\",\"index\":1,\"direction\":1,"
            "\"centerline\":[[0,0],[0.3,0]],\"length_m\":100,"
            "\"successors\":[]}]}],"
            "\"landmarks\":{"
            "\"traffic_lights\":[{\"id\":1,\"x\":10,\"green_s\":10},"
            "{\"id\":1,\"x\":20,\"green_s\":10}],"
            "\"stop_lines\":[{}],"
            "\"construction_zones\":[{\"x_start\":1e308,"
            "\"x_end\":-1e308}]}}");
        char mabs[256], scen[1024];
        snprintf(mabs, sizeof(mabs), "%s", mp);
        snprintf(scen, sizeof(scen),
                 "{\"name\":\"r10lm\",\"duration_s\":10,"
                 "\"map_file\":\"%s\",\"ego\":{\"x\":0,\"y\":0},"
                 "\"actors\":[]}", mabs);
        path = _write_fixture("r10_lm_scen", scen);
        TEST("stub lane length_m=100 loads; garbage landmarks none");
        sc = scenario_load(path);
        ASSERT(sc != NULL && sc->load_degraded &&
               sc->traffic_light_count == 0 &&
               sc->stop_line_count == 0 &&
               sc->construction_zone_count == 0,
               "dup-id/garbage landmark groups must not inject "
               "(tl=%d sl=%d cz=%d)",
               sc ? sc->traffic_light_count : -1,
               sc ? sc->stop_line_count : -1,
               sc ? sc->construction_zone_count : -1);
        scenario_free(sc);
        remove(path);
        remove(mabs);
    }
    {
        const char* mp = _write_fixture("kun9_r10_lm_ok_map",
            "{\"roads\":[{\"id\":\"r0\","
            "\"centerline\":[[0,0],[100,0]],\"lanes\":["
            "{\"id\":\"r0.lane.1\",\"index\":1,\"direction\":1,"
            "\"centerline\":[[0,0],[100,0]],\"successors\":[]}]}],"
            "\"landmarks\":{"
            "\"stop_lines\":[{\"id\":0,\"x\":50,\"y\":0}],"
            "\"construction_zones\":[{\"id\":0,\"x\":60,\"length\":20,"
            "\"width\":3.5}]}}");
        char mabs[256], scen[1024];
        snprintf(mabs, sizeof(mabs), "%s", mp);
        snprintf(scen, sizeof(scen),
                 "{\"name\":\"r10lmok\",\"duration_s\":10,"
                 "\"map_file\":\"%s\",\"ego\":{\"x\":0,\"y\":0},"
                 "\"actors\":[]}", mabs);
        path = _write_fixture("r10_lm_ok_scen", scen);
        TEST("valid landmarks stop/construction inject DEGRADED");
        sc = scenario_load(path);
        ASSERT(sc != NULL && sc->load_degraded &&
               sc->stop_line_count == 1 &&
               sc->construction_zone_count == 1,
               "valid groups inject but unbound-degraded "
               "(sl=%d cz=%d degraded=%d)",
               sc ? sc->stop_line_count : -1,
               sc ? sc->construction_zone_count : -1,
               sc ? (int)sc->load_degraded : -1);
        scenario_free(sc);
        remove(path);
        remove(mabs);
    }
    PASS();
}


/* ── ⑨ R11（架构 8.9 / 可靠性 9.0）──────────────────────────────
 * landmarks 缺席 id 默认后重复（架构 G1）、stop heading 验而不
 * 解析 + has_left_arrow 三组放行（架构 G2）。 */
static void test_scenario_load_r11_hardening(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    ScenarioConfig* sc;
    const char* path;

    /* Landmarks: [{id:1},{no id}] traffic + [{x},{id:0}] stop must
     * inject with unique ids (position default avoids explicit). */
    {
        const char* mp = _write_fixture("kun9_r11_lm_map",
            "{\"roads\":[{\"id\":\"r0\","
            "\"centerline\":[[0,0],[100,0]],\"lanes\":["
            "{\"id\":\"r0.lane.1\",\"index\":1,\"direction\":1,"
            "\"centerline\":[[0,0],[100,0]],\"successors\":[]}]}],"
            "\"landmarks\":{"
            "\"traffic_lights\":[{\"id\":1,\"x\":10,\"green_s\":10},"
            "{\"x\":20,\"green_s\":10}],"
            "\"stop_lines\":[{\"x\":30,\"heading\":1.25},"
            "{\"id\":0,\"x\":40}],"
            "\"construction_zones\":[{\"id\":1,\"x\":60},"
            "{\"x\":70}]}}");
        char mabs[256], scen[1024];
        snprintf(mabs, sizeof(mabs), "%s", mp);
        snprintf(scen, sizeof(scen),
                 "{\"name\":\"r11lm\",\"duration_s\":10,"
                 "\"map_file\":\"%s\",\"ego\":{\"x\":0,\"y\":0},"
                 "\"actors\":[]}", mabs);
        path = _write_fixture("r11_lm_scen", scen);
        TEST("landmarks missing-id defaults stay unique, heading kept");
        sc = scenario_load(path);
        ASSERT(sc != NULL && sc->traffic_light_count == 2 &&
               sc->traffic_lights[0].id == 1 &&
               sc->traffic_lights[1].id != 1 &&
               sc->stop_line_count == 2 &&
               sc->stop_lines[0].id != 0 &&
               sc->stop_lines[1].id == 0 &&
               sc->stop_lines[0].heading == 1.25 &&
               sc->construction_zone_count == 2 &&
               sc->construction_zones[0].id == 1 &&
               sc->construction_zones[1].id != 1,
               "default ids must not collide; stop heading parsed "
               "(tl=%d,%d sl=%d,%d h=%g cz=%d,%d)",
               sc ? sc->traffic_lights[0].id : -99,
               sc ? sc->traffic_lights[1].id : -99,
               sc ? sc->stop_lines[0].id : -99,
               sc ? sc->stop_lines[1].id : -99,
               sc ? sc->stop_lines[0].heading : -99.0,
               sc ? sc->construction_zones[0].id : -99,
               sc ? sc->construction_zones[1].id : -99);
        scenario_free(sc);
        remove(path);
        remove(mabs);
    }

    /* has_left_arrow on stop/construction: unknown key for those
     * groups, whole group not injected; traffic keeps it. */
    {
        const char* mp = _write_fixture("kun9_r11_hla_map",
            "{\"roads\":[{\"id\":\"r0\","
            "\"centerline\":[[0,0],[100,0]],\"lanes\":["
            "{\"id\":\"r0.lane.1\",\"index\":1,\"direction\":1,"
            "\"centerline\":[[0,0],[100,0]],\"successors\":[]}]}],"
            "\"landmarks\":{"
            "\"traffic_lights\":[{\"id\":0,\"x\":10,\"green_s\":10,"
            "\"has_left_arrow\":true,\"left_green_s\":5}],"
            "\"stop_lines\":[{\"x\":30,\"has_left_arrow\":true}],"
            "\"construction_zones\":[{\"x\":60,"
            "\"has_left_arrow\":true}]}}");
        char mabs[256], scen[1024];
        snprintf(mabs, sizeof(mabs), "%s", mp);
        snprintf(scen, sizeof(scen),
                 "{\"name\":\"r11hla\",\"duration_s\":10,"
                 "\"map_file\":\"%s\",\"ego\":{\"x\":0,\"y\":0},"
                 "\"actors\":[]}", mabs);
        path = _write_fixture("r11_hla_scen", scen);
        TEST("has_left_arrow stop/construction groups not injected");
        sc = scenario_load(path);
        ASSERT(sc != NULL && sc->traffic_light_count == 1 &&
               sc->traffic_lights[0].has_left_arrow &&
               sc->stop_line_count == 0 &&
               sc->construction_zone_count == 0,
               "has_left_arrow is traffic-only "
               "(tl=%d sl=%d cz=%d)",
               sc ? sc->traffic_light_count : -1,
               sc ? sc->stop_line_count : -1,
               sc ? sc->construction_zone_count : -1);
        scenario_free(sc);
        remove(path);
        remove(mabs);
    }

    /* Scenario-body arrays share the allocator: explicit duplicate
     * degrades + reassigns, missing id avoids explicit. */
    path = _write_fixture("r11_body_ids",
        "{\"name\":\"x\",\"duration_s\":10,"
        "\"road_network\":{\"edges\":[{\"id\":0,\"lanes\":2,"
        "\"nodes\":[[0,0],[100,0]]}]},\"actors\":[],"
        "\"traffic_lights\":[{\"id\":1,\"x\":10,\"green_s\":10},"
        "{\"x\":20,\"green_s\":10},{\"id\":1,\"x\":30,"
        "\"green_s\":10}],"
        "\"stop_lines\":[{\"x\":40,\"heading\":-0.5}]}");
    TEST("body traffic ids unique, dup degraded, heading parsed");
    sc = scenario_load(path);
    ASSERT(sc != NULL && sc->load_degraded &&
           sc->traffic_light_count == 3 &&
           sc->traffic_lights[0].id == 1 &&
           sc->traffic_lights[1].id != 1 &&
           sc->traffic_lights[2].id != 1 &&
           sc->traffic_lights[1].id != sc->traffic_lights[2].id &&
           sc->stop_line_count == 1 &&
           sc->stop_lines[0].heading == -0.5,
           "body ids unique + dup degraded (ids=%d,%d,%d h=%g)",
           sc ? sc->traffic_lights[0].id : -99,
           sc ? sc->traffic_lights[1].id : -99,
           sc ? sc->traffic_lights[2].id : -99,
           sc ? sc->stop_lines[0].heading : -99.0);
    scenario_free(sc);
    remove(path);
    PASS();
}

/* ── ⑨ 存量漂移门禁（R4 架构席 G3）──────────────────────────────
 * 已知字段表是手抄副本：新增读键未登记会在存量全量加载时冒出
 * unknown degraded。把「内嵌场景全量加载 + degraded 基线」钉进
 * test_modules（CTest 内执行），漂移即红。map 声明场景跳过
 * （大图加载慢，52 全量由验收脚本跑）；找不到 scenarios 目录
 * （非仓内运行）时明说跳过，不假绿。 */
static void test_scenario_stock_drift_gate(void) {
    unsetenv("FLOW_SCENARIO_LOAD_LENIENT");
    TEST("stock embedded scenarios load, degraded baseline pinned");
#ifndef _WIN32
    const char* dirs[] = {"scenarios", "../scenarios", "../../scenarios"};
    const char* dir = NULL;
    const char* env_dir = getenv("FLOW_SCENARIOS_DIR");
    if (env_dir && env_dir[0]) dir = env_dir;
    DIR* d = NULL;
    for (size_t i = 0; !d && i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        const char* cand = dir ? dir : dirs[i];
        d = opendir(cand);
        if (d) dir = cand;
        if (dir && env_dir) break;
    }
    if (!d) {
        printf("⏭ SKIP (scenarios dir not found)\n");
        return;
    }
    int total = 0, embedded = 0, ok = 0, degraded = 0;
    char degraded_names[1024] = {0};
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        const char* name = ent->d_name;
        size_t nlen = strlen(name);
        if (nlen < 6 || strcmp(name + nlen - 5, ".json") != 0) continue;
        total++;
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        FILE* fp = fopen(path, "rb");
        if (!fp) continue;
        fseek(fp, 0, SEEK_END);
        long len = ftell(fp);
        rewind(fp);
        char* buf = (char*)malloc((size_t)len + 1);
        size_t rd = fread(buf, 1, (size_t)len, fp);
        fclose(fp);
        buf[rd] = '\0';
        /* Real parse, not text scan (R6 arch G3): a top-level string
         * VALUE "map_file" (e.g. {"name":"map_file"}) must not skip
         * an embedded scenario, and an escaped key must not slip
         * past. cJSON top-level key lookup is the ground truth the
         * loader itself uses. Unparseable stock file = gate failure
         * via ok<embedded below, not a silent skip. */
        bool declares_map = false;
        {
            cJSON* doc = cJSON_Parse(buf);
            if (doc) {
                declares_map =
                    cJSON_GetObjectItemCaseSensitive(doc, "map_file") ||
                    cJSON_GetObjectItemCaseSensitive(doc, "map_id");
                cJSON_Delete(doc);
            }
        }
        free(buf);
        if (declares_map) continue;
        embedded++;
        ScenarioConfig* sc = scenario_load(path);
        if (sc) {
            ok++;
            if (sc->load_degraded) {
                degraded++;
                /* Pin identity + reason, not just the net count: one
                 * fixed + one new degraded must not cancel out. */
                size_t cur = strlen(degraded_names);
                snprintf(degraded_names + cur,
                         sizeof(degraded_names) - cur, "%s(%s);", name,
                         sc->load_degraded_reason);
            }
            scenario_free(sc);
        } else {
            printf("\n    stock scenario failed to load: %s\n", path);
        }
    }
    closedir(d);
    printf("\n    stock: total=%d embedded=%d ok=%d degraded=%d\n",
           total, embedded, ok, degraded);
    ASSERT(total == 52, "stock scenario count drifted: %d != 52", total);
    ASSERT(ok == embedded, "embedded stock scenarios must all load");
    /* 基线：suite.json scenarios 截断 + right_turn_side_parking
     * length_m/curvature 声明几何 degraded。新增 degraded 先查
     * 是不是字段表未登记新读键，再更新基线并说明。 */
    ASSERT_EQ(degraded, 2, "embedded degraded baseline drifted: %s",
              degraded_names);
    ASSERT(strstr(degraded_names, "suite.json(") != NULL &&
           strstr(degraded_names, "right_turn_side_parking.json(") != NULL,
           "degraded identity drifted: %s", degraded_names);
    /* Reason pinned too, not just names (R6 arch G3): suite degrades
     * on scenarios truncation, side_parking on declared geometry. */
    ASSERT(strstr(degraded_names, "scenarios") != NULL &&
           strstr(degraded_names, "length_m/curvature_profile only") != NULL,
           "degraded reason drifted: %s", degraded_names);
    PASS();
#else
    printf("⏭ SKIP (dirent gate POSIX only)\n");
#endif
}

static void test_nmea_checksum(void) {
    TEST("nmea checksum computation");
    /* Known GPGGA sentence, checksum 0x47 */
    uint8_t cs = nmea_checksum("$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,");
    ASSERT_EQ(cs, 0x47, "checksum mismatch");
    PASS();
}

static void test_nmea_gga(void) {
    TEST("nmea parse GGA (lat/lon/accuracy)");
    NmeaParser p;
    nmea_parser_init(&p);
    GpsData g;
    int rc = nmea_parse_line(&p,
        "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47", &g);
    ASSERT_EQ(rc, NMEA_OK, "GGA parse failed");
    /* 4807.038 N = 48 + 07.038/60 = 48.1173 deg */
    ASSERT(fabs(g.latitude - 48.1173) < 1e-3, "lat wrong: %f", g.latitude);
    /* 01131.000 E = 11 + 31/60 = 11.51667 deg */
    ASSERT(fabs(g.longitude - 11.51667) < 1e-3, "lon wrong: %f", g.longitude);
    ASSERT(fabs(g.accuracy_m - 4.5) < 1e-3, "accuracy wrong: %f", g.accuracy_m);
    PASS();
}

static void test_nmea_rmc(void) {
    TEST("nmea parse RMC (speed knots->m/s, heading)");
    NmeaParser p;
    nmea_parser_init(&p);
    GpsData g;
    int rc = nmea_parse_line(&p,
        "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A", &g);
    ASSERT_EQ(rc, NMEA_OK, "RMC parse failed");
    /* 22.4 knots = 22.4 * 0.514444 = 11.52 m/s */
    ASSERT(fabs(g.speed_mps - 11.52) < 0.05, "speed wrong: %f", g.speed_mps);
    ASSERT(fabs(g.heading_deg - 84.4) < 1e-3, "heading wrong: %f", g.heading_deg);
    PASS();
}

static void test_nmea_southern_western(void) {
    TEST("nmea S/W quadrant sign");
    NmeaParser p;
    nmea_parser_init(&p);
    GpsData g;
    int rc = nmea_parse_line(&p,
        "$GPRMC,081836,A,3751.65,S,14507.36,E,000.0,360.0,130998,011.3,E*62", &g);
    ASSERT_EQ(rc, NMEA_OK, "RMC parse failed");
    ASSERT(g.latitude < 0.0, "southern lat should be negative: %f", g.latitude);
    ASSERT(g.longitude > 0.0, "eastern lon should be positive: %f", g.longitude);
    PASS();
}

static void test_nmea_bad_checksum(void) {
    TEST("nmea rejects bad checksum");
    NmeaParser p;
    nmea_parser_init(&p);
    int rc = nmea_parse_line(&p,
        "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*00", NULL);
    ASSERT_EQ(rc, NMEA_ERR_CHECKSUM, "should reject bad checksum");
    ASSERT_EQ(p.sentences_bad, 1, "bad counter not incremented");
    PASS();
}

static void test_nmea_no_fix(void) {
    TEST("nmea RMC void status = no fix");
    NmeaParser p;
    nmea_parser_init(&p);
    int rc = nmea_parse_line(&p,
        "$GPRMC,123519,V,,,,,,,230394,,*33", NULL);
    ASSERT_EQ(rc, NMEA_ERR_NO_FIX, "void status should be NO_FIX");
    ASSERT(!p.has_position, "position should not be set");
    PASS();
}

static void test_nmea_gnss_talker(void) {
    TEST("nmea accepts GN/GL/BD talker ids");
    NmeaParser p;
    nmea_parser_init(&p);
    GpsData g;
    /* GNRMC (multi-constellation) should be accepted like GPRMC */
    int rc = nmea_parse_line(&p,
        "$GNRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*74", &g);
    ASSERT_EQ(rc, NMEA_OK, "GNRMC should be parsed");
    PASS();
}

static void test_nmea_non_nmea(void) {
    TEST("nmea rejects non-NMEA line");
    NmeaParser p;
    nmea_parser_init(&p);
    int rc = nmea_parse_line(&p, "hello world", NULL);
    ASSERT_EQ(rc, NMEA_ERR_FORMAT, "non-NMEA should be FORMAT error");
    PASS();
}

static void test_nmea_merge(void) {
    TEST("nmea merges GGA position + RMC velocity");
    NmeaParser p;
    nmea_parser_init(&p);
    nmea_parse_line(&p,
        "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47", NULL);
    GpsData g;
    int rc = nmea_parse_line(&p,
        "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A", &g);
    ASSERT_EQ(rc, NMEA_OK, "RMC parse failed");
    /* position from GGA still present, velocity from RMC now present */
    ASSERT(fabs(g.latitude - 48.1173) < 1e-3, "lat lost after merge");
    ASSERT(g.speed_mps > 0.0, "speed not merged");
    ASSERT(p.has_position && p.has_velocity, "flags not both set");
    PASS();
}

static void test_nmea_invalid_coord(void) {
    TEST("nmea rejects non-numeric coordinate");
    NmeaParser p;
    nmea_parser_init(&p);
    /* valid checksum, garbage coord, empty velocity → nothing valid to update */
    int rc = nmea_parse_line(&p,
        "$GPRMC,123519,A,ABCD.EF,N,ABCD.EF,E,,,230394,*03", NULL);
    ASSERT(rc != NMEA_OK, "garbage coord should not yield OK");
    ASSERT(!p.has_position, "position must remain unset on bad coord");
    PASS();
}

/* ── NMEA UTC → epoch 微秒转换 ─────────────────────────────── */

static void test_nmea_utc_epoch_known(void) {
    TEST("nmea_utc_to_epoch_us: 2000-01-01 00:00:00 = 946684800e6 μs");
    /* 2000-01-01 00:00:00 UTC 是已知 epoch: 946684800 s */
    uint64_t ts = nmea_utc_to_epoch_us("000000", "010100");
    ASSERT_EQ(ts, 946684800000000ULL, "2000-01-01 epoch mismatch");
    PASS();
}

static void test_nmea_utc_epoch_1994(void) {
    TEST("nmea_utc_to_epoch_us: 1994-03-23 12:35:19 = 764426119e6 μs");
    /* RMC 测试句里的日期 230394=1994-03-23, 时间 123519=12:35:19
     * days_from_civil(1994,3,23)=8847 → 8847*86400=764380800
     * + 12*3600+35*60+19 = 45319 → 总 764426119 s */
    uint64_t ts = nmea_utc_to_epoch_us("123519", "230394");
    ASSERT_EQ(ts, 764426119000000ULL, "1994-03-23 epoch mismatch");
    PASS();
}

static void test_nmea_utc_epoch_subsecond(void) {
    TEST("nmea_utc_to_epoch_us: 亚秒精度 (.500 = +500000 μs)");
    uint64_t ts0 = nmea_utc_to_epoch_us("120000", "010100");
    uint64_t ts1 = nmea_utc_to_epoch_us("120000.500", "010100");
    ASSERT(ts1 - ts0 == 500000ULL, "sub-second diff should be 500000 μs (got %llu)",
          (unsigned long long)(ts1 - ts0));
    PASS();
}

static void test_nmea_utc_rejects_garbage(void) {
    TEST("nmea_utc_to_epoch_us: rejects malformed input");
    ASSERT_EQ(nmea_utc_to_epoch_us("", "010100"), 0ULL, "empty time should fail");
    ASSERT_EQ(nmea_utc_to_epoch_us("120000", ""), 0ULL, "empty date should fail");
    ASSERT_EQ(nmea_utc_to_epoch_us("ABCDEF", "010100"), 0ULL, "non-numeric time");
    ASSERT_EQ(nmea_utc_to_epoch_us("120000", "0101"), 0ULL, "short date");
    ASSERT_EQ(nmea_utc_to_epoch_us("250000", "010100"), 0ULL, "hour>23");
    ASSERT_EQ(nmea_utc_to_epoch_us("120000", "320100"), 0ULL, "day>31");
    ASSERT_EQ(nmea_utc_to_epoch_us("120000", "011300"), 0ULL, "month>12");
    PASS();
}

static void test_nmea_rmc_sets_gnss_timestamp(void) {
    TEST("nmea RMC sets timestamp_us from GNSS UTC");
    NmeaParser p;
    nmea_parser_init(&p);
    GpsData g;
    /* 标准 RMC 测试句: 时间 123519, 日期 230394 */
    int rc = nmea_parse_line(&p,
        "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A", &g);
    ASSERT_EQ(rc, NMEA_OK, "RMC parse failed");
    ASSERT(p.has_gnss_time, "has_gnss_time should be true after RMC");
    ASSERT_EQ(g.timestamp_us, 764426119000000ULL, "GNSS timestamp mismatch");
    PASS();
}

static void test_nmea_gga_reuses_rmc_date(void) {
    TEST("nmea GGA reuses cached RMC date for timestamp");
    NmeaParser p;
    nmea_parser_init(&p);
    /* 先发 RMC 缓存日期 */
    nmea_parse_line(&p,
        "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A", NULL);
    ASSERT(p.has_gnss_time, "RMC should set has_gnss_time");
    /* 再发 GGA，用 GGA 的时间 + 缓存的日期 */
    GpsData g;
    int rc = nmea_parse_line(&p,
        "$GPGGA,123520,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*4D", &g);
    ASSERT_EQ(rc, NMEA_OK, "GGA parse failed");
    /* GGA 时间 123520 = 12:35:20, 日期复用 230394 → epoch 应比 RMC 的多 1 秒 */
    ASSERT(g.timestamp_us == 764426119000000ULL + 1000000ULL,
           "GGA should reuse RMC date (got %llu)", (unsigned long long)g.timestamp_us);
    PASS();
}


static void test_nmea_strict_fail_closed(void) {
    TEST("nmea strict: checksum/range/quad/date/transactional");
    NmeaParser p;
    GpsData g;
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p,
        "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,",
        &g) == NMEA_ERR_CHECKSUM, "missing checksum rejected");
    ASSERT(nmea_parse_line(&p,
        "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47XX",
        &g) == NMEA_ERR_CHECKSUM, "trailing garbage rejected");
    ASSERT(nmea_parse_line(&p,
        "$GPRMC,123519,A,9107.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6E",
        &g) != NMEA_OK, "lat>90 rejected");
    ASSERT(nmea_parse_line(&p,
        "$GPRMC,123519,A,4807.038,X,01131.000,E,022.4,084.4,230394,003.1,W*7C",
        &g) != NMEA_OK, "bad quadrant rejected");
    ASSERT(nmea_parse_line(&p,
        "$GPRMC,123519,A,4807.038,N,01131.000,E,-5.0,084.4,230394,003.1,W*46",
        &g) != NMEA_OK, "negative speed rejected");
    ASSERT(nmea_parse_line(&p,
        "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,999.0,230394,003.1,W*6B",
        &g) != NMEA_OK, "course>360 rejected");
    ASSERT(nmea_parse_line(&p,
        "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,310294,003.1,W*68",
        &g) != NMEA_OK, "Feb 31 rejected");
    ASSERT_EQ(nmea_utc_to_epoch_us("123519.5x", "230394"), 0ULL,
              "garbage fraction rejected");
    ASSERT(nmea_utc_to_epoch_us("123519", "290200") != 0,
           "leap day 2000 accepted");
    ASSERT(nmea_parse_line(&p,
        "$GPRMC,123519,Q,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*7A",
        &g) != NMEA_OK, "bad status rejected");
    ASSERT(!p.has_position, "no partial commit from bad frames");
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p,
        "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47",
        &g) == NMEA_OK, "baseline GGA ok");
    double lat0 = p.last.latitude;
    ASSERT(nmea_parse_line(&p,
        "$GPGGA,123519,4807.038,N,01131.000,E,1,08,garbage,545.4,M,46.9,M,,*15",
        &g) != NMEA_OK, "garbage hdop rejected");
    ASSERT(p.last.latitude == lat0, "state unpolluted after bad frame");
    char long_line[256];
    memset(long_line, 'A', sizeof(long_line) - 1);
    long_line[sizeof(long_line) - 1] = '\0';
    memcpy(long_line, "$GPGGA,123519,4807.038,N,", 26);
    ASSERT(nmea_parse_line(&p, long_line, &g) != NMEA_OK,
           "overlong line rejected");
    PASS();
}

/* 带校验和拼句 helper（body 不含 $ 与 *HH） */
static const char* nmea_mk(char* buf, size_t cap, const char* body) {
    unsigned cs = 0;
    for (const char* c = body; *c; c++) cs ^= (unsigned char)*c;
    snprintf(buf, cap, "$%s*%02X", body, cs);
    return buf;
}

static void test_nmea_freshness_and_strict_fields(void) {
    TEST("nmea field freshness/validity + strict decimal/tail");
    char line[192];
    NmeaParser p;
    GpsData g;
    nmea_parser_init(&p);
    /* 基线 RMC+GGA：速度/航向/精度/时间全有效 */
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W,A"),
        &g) == NMEA_OK, "baseline RMC ok");
    ASSERT(p.has_speed && p.has_heading && p.has_gnss_time &&
           g.speed_mps > 11.0f, "baseline velocity valid");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPGGA,123520,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,"),
        &g) == NMEA_OK, "baseline GGA ok");
    ASSERT(p.has_accuracy && g.accuracy_m > 4.0f && g.speed_mps > 11.0f,
           "GGA keeps fresh RMC speed + own accuracy");

    /* RMC 速度/航向字段为空：立即失效 NaN，不保留旧值冒充 */
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123521,A,4807.038,N,01131.000,E,,,230394,,"),
        &g) == NMEA_OK, "empty speed/course RMC ok");
    ASSERT(!p.has_speed && !p.has_heading && !p.has_velocity &&
           isnan(g.speed_mps) && isnan(g.heading_deg),
           "empty speed/course invalidated, not stale");

    /* 恢复速度后 RMC 停发、GGA 续发：超过 3 条过期失效 */
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123522,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && p.has_speed, "speed restored");
    for (int i = 0; i < 4; i++) {
        char body[128];
        snprintf(body, sizeof(body),
                 "GPGGA,12352%d,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,",
                 3 + i);
        ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line), body),
               &g) == NMEA_OK, "GGA stream ok");
    }
    ASSERT(!p.has_speed && isnan(g.speed_mps),
           "speed expires when RMC stops, GGA continues");

    /* HDOP=0 / 空 HDOP：0 拒绝整帧，空使 accuracy 失效 */
    uint32_t bad0 = p.sentences_bad;
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPGGA,123530,4807.038,N,01131.000,E,1,08,0,545.4,M,46.9,M,,"),
        &g) == NMEA_ERR_FORMAT && p.sentences_bad == bad0 + 1,
           "HDOP=0 rejected");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPGGA,123531,4807.038,N,01131.000,E,1,08,,545.4,M,46.9,M,,"),
        &g) == NMEA_OK && !p.has_accuracy && isnan(g.accuracy_m),
           "empty HDOP invalidates accuracy");

    /* 十进制严格：十六进制/科学计数/空白/加号全拒绝 */
    const char* bad_speeds[] = {"0x1p4", "1e2", " 22.4", "+22.4", "22.4 "};
    for (size_t i = 0; i < sizeof(bad_speeds) / sizeof(bad_speeds[0]); i++) {
        char body[160];
        snprintf(body, sizeof(body),
                 "GPRMC,123532,A,4807.038,N,01131.000,E,%s,084.4,230394,,",
                 bad_speeds[i]);
        ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line), body),
               &g) == NMEA_ERR_FORMAT, "non-decimal speed rejected: %s",
               bad_speeds[i]);
    }
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPGGA,123533,4807.038,N,01131.000,E,+1,08,0.9,545.4,M,46.9,M,,"),
        &g) == NMEA_ERR_FORMAT, "fix=+1 rejected");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPGGA,123533,4807.038,N,01131.000,E,1, 8,0.9,545.4,M,46.9,M,,"),
        &g) == NMEA_ERR_FORMAT, "nsat with space rejected");

    /* 尾部语义字段：海拔垃圾/mode 垃圾/超字段数拒绝；mode=N 无定位 */
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPGGA,123534,4807.038,N,01131.000,E,1,08,0.9,GARBAGE,M,46.9,M,,"),
        &g) == NMEA_ERR_FORMAT, "garbage altitude rejected");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123535,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W,Z"),
        &g) == NMEA_ERR_FORMAT, "garbage mode rejected");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123535,A,4807.038,N,01131.000,E,022.4,084.4,230394,,,A,S,EXTRA"),
        &g) == NMEA_ERR_FORMAT, "excess tail fields rejected");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123536,A,4807.038,N,01131.000,E,022.4,084.4,230394,,,N"),
        &g) == NMEA_ERR_NO_FIX && !p.has_position,
           "mode=N is NO_FIX and clears position");

    /* NO_FIX 先验字段：垃圾坐标的 V 帧计 bad 不计 ok */
    uint32_t ok0 = p.sentences_ok;
    bad0 = p.sentences_bad;
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123537,V,GARBAGE,N,GARBAGE,E,,,230394,,"),
        &g) == NMEA_ERR_FORMAT &&
           p.sentences_ok == ok0 && p.sentences_bad == bad0 + 1,
           "void frame with garbage fields counted bad");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPGGA,123538,,,,,0,,,,,,,,"),
        &g) == NMEA_ERR_NO_FIX && !p.has_position && isnan(p.last.latitude),
           "fix=0 empty fields NO_FIX clears state");

    /* 时间字段双空：时间戳失效清 0，不保留旧值 */
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && g.timestamp_us != 0, "timestamp baseline");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,,A,4807.038,N,01131.000,E,022.4,084.4,,,"),
        &g) == NMEA_OK && !p.has_gnss_time && g.timestamp_us == 0,
           "empty time/date invalidates timestamp");
    PASS();
}

static void test_nmea_timestamp_date_freshness(void) {
    TEST("nmea timestamp date freshness: midnight rollback + RMC stop");
    char line[192];
    NmeaParser p;
    GpsData g;
    nmea_parser_init(&p);
    /* 23:59:59 RMC 后 GGA 00:00:01：旧日期拼出回退 86398s 的
     * 时间戳且 has_gnss_time 恒真；现失效为 0 不发布回退值 */
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,235959,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && p.has_gnss_time && g.timestamp_us != 0,
        "pre-midnight RMC timestamp valid");
    uint64_t ts_before = g.timestamp_us;
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPGGA,000001,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,"),
        &g) == NMEA_OK && !p.has_gnss_time && g.timestamp_us == 0,
        "cross-midnight GGA timestamp invalidated, not rolled back");
    /* 后续 GGA 不得恢复旧日期时间戳（缓存日期已弃） */
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPGGA,000002,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,"),
        &g) == NMEA_OK && !p.has_gnss_time && g.timestamp_us == 0,
        "stale date not resurrected by next GGA");
    /* 新日期 RMC 恢复且时间戳单调前进（拒绝后仍可用） */
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,000003,A,4807.038,N,01131.000,E,022.4,084.4,240394,,"),
        &g) == NMEA_OK && p.has_gnss_time &&
        g.timestamp_us > ts_before,
        "new-date RMC restores monotonic timestamp");

    /* RMC 停发、GGA 续发：日期超过 3 条过期，timestamp 失效
     * （旧实现连发 20 条 GGA 仍用冻结日期刷新 validity） */
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && p.has_gnss_time, "baseline RMC");
    for (int i = 0; i < 5; i++) {
        char body[128];
        snprintf(body, sizeof(body),
                 "GPGGA,12352%d,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,",
                 i);
        ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line), body),
               &g) == NMEA_OK, "GGA-only stream ok");
    }
    ASSERT(!p.has_gnss_time && g.timestamp_us == 0,
           "timestamp expires when RMC stops, GGA continues");
    /* RMC 日期回退（整天）同样失效，不发布 */
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,240394,,"),
        &g) == NMEA_OK && p.has_gnss_time, "day2 baseline");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123520,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && !p.has_gnss_time && g.timestamp_us == 0,
        "RMC date rollback invalidated");
    PASS();
}

static void test_nmea_timestamp_epoch_gate(void) {
    TEST("nmea timestamp epoch gate: future poison + reanchor + jitter");
    char line[192];
    NmeaParser p;
    GpsData g;

    /* 单帧未来日期（+1 年）不得毒化：不发布、不抬高水位，
     * 后续正确帧立即恢复（旧实现正确帧全失效无恢复口） */
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && p.has_gnss_time, "baseline RMC");
    uint64_t ts0 = g.timestamp_us;
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123520,A,4807.038,N,01131.000,E,022.4,084.4,230395,,"),
        &g) == NMEA_OK && !p.has_gnss_time && g.timestamp_us == 0,
        "single future-date frame not published");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123521,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && p.has_gnss_time &&
        g.timestamp_us == ts0 + 2000000ULL,
        "correct frame recovers immediately after poison");
    ASSERT(p.ts_reanchors == 0 && p.ts_rollbacks == 1,
           "poison counted, no reanchor (reanchors=%u rollbacks=%u)",
           p.ts_reanchors, p.ts_rollbacks);

    /* 首帧即未来日期（高水位被毒化）后，连续 3 条一致
     * 正确 RMC 重锚新纪元并发布（拒绝后仍可用） */
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230330,,"),
        &g) == NMEA_OK && p.has_gnss_time, "first frame future date");
    const char* times[3] = {"123520", "123521", "123522"};
    for (int i = 0; i < 3; i++) {
        char body[128];
        snprintf(body, sizeof(body),
                 "GPRMC,%s,A,4807.038,N,01131.000,E,022.4,084.4,230394,,",
                 times[i]);
        ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line), body),
               &g) == NMEA_OK, "correct RMC %d ok", i);
        if (i < 2)
            ASSERT(!p.has_gnss_time && g.timestamp_us == 0,
                   "candidate %d not yet confirmed", i);
    }
    ASSERT(p.has_gnss_time && g.timestamp_us != 0 &&
           p.ts_reanchors == 1,
           "third consistent RMC reanchors epoch (reanchors=%u)",
           p.ts_reanchors);
    /* 重锚后 GGA 用新纪元日期正常组装 */
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPGGA,123523,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,"),
        &g) == NMEA_OK && p.has_gnss_time,
        "GGA assembles in reanchored epoch");

    /* 乱序小回退（1s）只失效当帧、保留日期：下一帧前进恢复
     * （旧实现弃缓存日期，后续 GGA 全失效等 RMC） */
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,120010,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && p.has_gnss_time, "jitter baseline");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPGGA,120009,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,"),
        &g) == NMEA_OK && !p.has_gnss_time && g.timestamp_us == 0,
        "1s out-of-order GGA invalidated");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPGGA,120011,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,"),
        &g) == NMEA_OK && p.has_gnss_time && g.timestamp_us != 0,
        "next GGA recovers, date retained");
    PASS();
}


static void test_nmea_epoch_candidate_consistency(void) {
    TEST("nmea epoch candidate: step cap + interruption + expiry");
    char line[192];
    NmeaParser p;
    GpsData g;

    /* 步长超帽重启计数：+301s 后逐日跳变三帧互不一致，
     * 不得攒满确认重锚（旧只验单调，任意跳变即重锚）；
     * 停在同一新纪元连续 3 条后才重锚（拒绝后仍可用） */
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,120000,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && p.has_gnss_time, "step-cap baseline");
    const char* jump[3] = {
        "GPRMC,120501,A,4807.038,N,01131.000,E,022.4,084.4,230394,,",
        "GPRMC,120502,A,4807.038,N,01131.000,E,022.4,084.4,240394,,",
        "GPRMC,120503,A,4807.038,N,01131.000,E,022.4,084.4,250394,,",
    };
    for (int i = 0; i < 3; i++)
        ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line), jump[i]),
               &g) == NMEA_OK && !p.has_gnss_time &&
               g.timestamp_us == 0, "inconsistent jump %d not published", i);
    ASSERT(p.ts_reanchors == 0 && p.ts_candidate_count == 1,
           "step cap restarts count (reanchors=%u count=%u)",
           p.ts_reanchors, p.ts_candidate_count);
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,120504,A,4807.038,N,01131.000,E,022.4,084.4,250394,,"),
        &g) == NMEA_OK && !p.has_gnss_time, "consistent candidate 2");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,120505,A,4807.038,N,01131.000,E,022.4,084.4,250394,,"),
        &g) == NMEA_OK && p.has_gnss_time && p.ts_reanchors == 1,
        "third consistent candidate reanchors");

    /* NO_FIX 隔断：候选攒到 2 后夹合法 NO_FIX，须重新攒满 */
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && p.has_gnss_time, "nofix baseline");
    const char* fut[2] = {"123520", "123521"};
    for (int i = 0; i < 2; i++) {
        char body[128];
        snprintf(body, sizeof(body),
                 "GPRMC,%s,A,4807.038,N,01131.000,E,022.4,084.4,230395,,",
                 fut[i]);
        ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line), body),
               &g) == NMEA_OK && !p.has_gnss_time, "future candidate %d", i);
    }
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123522,V,4807.038,N,01131.000,E,022.4,084.4,230395,,"),
        &g) == NMEA_ERR_NO_FIX && p.ts_candidate_count == 0,
        "NO_FIX clears candidate");
    const char* fut2[3] = {"123523", "123524", "123525"};
    for (int i = 0; i < 3; i++) {
        char body[128];
        snprintf(body, sizeof(body),
                 "GPRMC,%s,A,4807.038,N,01131.000,E,022.4,084.4,230395,,",
                 fut2[i]);
        ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line), body),
               &g) == NMEA_OK, "post-nofix candidate %d ok", i);
        if (i < 2)
            ASSERT(!p.has_gnss_time, "post-nofix candidate %d unconfirmed", i);
    }
    ASSERT(p.has_gnss_time && p.ts_reanchors == 1,
           "reanchor only after 3 fresh candidates");

    /* 坏帧隔断：校验和错误帧清候选，重新攒满才重锚 */
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && p.has_gnss_time, "badframe baseline");
    for (int i = 0; i < 2; i++) {
        char body[128];
        snprintf(body, sizeof(body),
                 "GPRMC,%s,A,4807.038,N,01131.000,E,022.4,084.4,230395,,",
                 fut[i]);
        ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line), body),
               &g) == NMEA_OK && !p.has_gnss_time, "badframe candidate %d", i);
    }
    ASSERT(nmea_parse_line(&p, "$GPRMC,broken*00", &g) != NMEA_OK &&
           p.ts_candidate_count == 0, "bad frame clears candidate");
    for (int i = 0; i < 3; i++) {
        char body[128];
        snprintf(body, sizeof(body),
                 "GPRMC,%s,A,4807.038,N,01131.000,E,022.4,084.4,230395,,",
                 fut2[i]);
        ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line), body),
               &g) == NMEA_OK, "post-bad candidate %d ok", i);
        if (i < 2)
            ASSERT(!p.has_gnss_time, "post-bad candidate %d unconfirmed", i);
    }
    ASSERT(p.has_gnss_time && p.ts_reanchors == 1,
           "reanchor after bad-frame restart");

    /* 句序过期 + 候选期 GGA：候选待确认时旧纪元 GGA 不发布
     * 也不清候选；超过 3 条已接受语句未刷新候选过期，
     * 下一条候选 RMC 重启计数 */
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,120000,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && p.has_gnss_time, "expiry baseline");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,120001,A,4807.038,N,01131.000,E,022.4,084.4,230395,,"),
        &g) == NMEA_OK && !p.has_gnss_time &&
        p.ts_candidate_count == 1, "expiry candidate 1");
    for (int i = 0; i < 3; i++) {
        char body[128];
        snprintf(body, sizeof(body),
                 "GPGGA,12000%d,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,",
                 i + 2);
        ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line), body),
               &g) == NMEA_OK && !p.has_gnss_time &&
               g.timestamp_us == 0 && p.ts_candidate_count == 1,
               "GGA %d held while candidate pending", i);
    }
    /* 候选句序过期：下一条候选 RMC 重启计数为 1，
     * 不得接着过期前的计数攒满确认 */
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,120006,A,4807.038,N,01131.000,E,022.4,084.4,230395,,"),
        &g) == NMEA_OK && !p.has_gnss_time &&
        p.ts_candidate_count == 1,
        "seq-expired candidate restarts at 1");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,120007,A,4807.038,N,01131.000,E,022.4,084.4,230395,,"),
        &g) == NMEA_OK && !p.has_gnss_time &&
        p.ts_candidate_count == 2, "fresh candidate 2");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,120008,A,4807.038,N,01131.000,E,022.4,084.4,230395,,"),
        &g) == NMEA_OK && p.has_gnss_time && p.ts_reanchors == 1,
        "fresh candidate 3 reanchors");

    /* 候选纪元内 GGA 交织：不计 ts_rollbacks、不隔断确认 */
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230330,,"),
        &g) == NMEA_OK && p.has_gnss_time, "in-candidate baseline future");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123520,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && !p.has_gnss_time && p.ts_rollbacks == 1,
        "rollback candidate 1 counted once");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPGGA,123521,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,"),
        &g) == NMEA_OK && !p.has_gnss_time && p.ts_rollbacks == 1 &&
        p.ts_candidate_count == 1,
        "in-candidate GGA held, not counted, candidate kept");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123522,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && !p.has_gnss_time, "rollback candidate 2");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,123523,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && p.has_gnss_time && p.ts_reanchors == 1,
        "rollback epoch reanchors with GGA interleaved");

    /* <=300s 前跳口径锁定：+299s 单帧发布抬高水位，
     * 正确帧经 3 条一致 RMC 重锚恢复 */
    nmea_parser_init(&p);
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,120000,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && p.has_gnss_time, "299 baseline");
    ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line),
        "GPRMC,120459,A,4807.038,N,01131.000,E,022.4,084.4,230394,,"),
        &g) == NMEA_OK && p.has_gnss_time,
        "+299s single frame publishes (documented tolerance)");
    const char* corr[3] = {"120001", "120002", "120003"};
    for (int i = 0; i < 3; i++) {
        char body[128];
        snprintf(body, sizeof(body),
                 "GPRMC,%s,A,4807.038,N,01131.000,E,022.4,084.4,230394,,",
                 corr[i]);
        ASSERT(nmea_parse_line(&p, nmea_mk(line, sizeof(line), body),
               &g) == NMEA_OK, "correct %d ok", i);
        if (i < 2)
            ASSERT(!p.has_gnss_time, "correct %d unconfirmed", i);
    }
    ASSERT(p.has_gnss_time && p.ts_reanchors == 1,
           "correct epoch reanchors after +299s poison");
    PASS();
}

int main(void) {
    printf("\n╔══════════════════════════════════════════╗\n");
    printf("║  FlowEngine Unit Tests                    ║\n");
    printf("╚══════════════════════════════════════════╝\n\n");

    /* ── Serializer ─────────────────────────── */
    printf("═══ Serializer ═══\n");
    test_fnv1a_hash();
    test_type_registry();
    test_schema_metadata();
    test_schema_compat();
    test_publish_typed_schema_metadata();  /* A-F4 */
    test_serialize_roundtrip();
    test_gen_serialize_roundtrip();
    test_msg_cast();
    test_endian_detection();

    /* ── State Machine ──────────────────────── */
    printf("\n═══ State Machine ═══\n");
    test_sm_lifecycle();
    test_sm_illegal_transition();
    test_sm_new_transitions();
    test_sm_illegal_policy();
    test_sm_guard();
    test_sm_reflection();
    test_sm_dynamic_rules();
    test_sm_guard_runtime_swap();

    /* ── 驾驶模式状态机 (NA/ACC/CP/NP/NOA) ──── */
    printf("\n═══ Driving Mode State Machine (NOA) ═══\n");
    test_sm_mode_switching_upgrade_chain();
    test_sm_mode_switching_guard_blocks_noa_without_route();
    test_sm_mode_switching_downgrade_on_conditions_lost();

    /* ── Scheduler ──────────────────────────── */
    printf("\n═══ Scheduler ═══\n");
    test_rate_control();
    test_latency_tracker();
    test_scheduler_register();

    /* ── Fusion ─────────────────────────────── */
    printf("\n═══ Fusion ═══\n");
    test_message_buffer();
    test_fusion_node();
    test_message_buffer_sim_clock();

    /* ── Message Bus (QoS) ──────────────────── */
    printf("\n═══ Message Bus / QoS ═══\n");
    test_bus_topic_stats();
    test_bus_qos_config();
    test_bus_qos_drop_latest();
    test_bus_qos_drop_oldest();
    test_bus_long_topic_truncation();
    test_bus_qos_lifespan();
    test_bus_qos_deadline_violations();

    /* ── Clock Service ──────────────────────── */
    printf("\n═══ Clock Service ═══\n");
    test_clock_real_mode();
    test_clock_sim_mode();
    test_clock_step_us();
    test_clock_sim_loop();
    test_clock_monotonic_wall_us();

    /* ── Scenario Loader ────────────────────── */
    printf("\n═══ Scenario Loader ═══\n");
    test_scenario_load_null();
    test_scenario_load_basic();
    test_scenario_load_with_route();
    test_scenario_to_json();
    test_scenario_free_null();
    test_scenario_load_declared_map_missing();
    test_scenario_load_map_id_traversal();
    test_scenario_load_route_chain_missing_road();
    test_scenario_load_malformed();
    test_scenario_load_truncation_visible();
    test_scenario_load_embedded_network_bypass();
    test_scenario_load_field_spelling_and_types();
    test_scenario_load_strict_json();
    test_scenario_load_malformed_entries_counted();
    test_scenario_load_candidate_and_landmarks();
    test_scenario_load_r3_hardening();
    test_scenario_load_r4_hardening();
    test_scenario_load_r5_hardening();
    test_scenario_load_r6_hardening();
    test_scenario_load_r7_hardening();
    test_scenario_load_r8_hardening();
    test_scenario_load_r9_hardening();
    test_scenario_load_r10_hardening();
    test_scenario_load_r11_hardening();
    test_scenario_stock_drift_gate();

    /* ── NMEA 0183 Parser (real GPS format) ── */
    printf("\n═══ NMEA 0183 Parser ═══\n");
    test_nmea_checksum();
    test_nmea_gga();
    test_nmea_rmc();
    test_nmea_southern_western();
    test_nmea_bad_checksum();
    test_nmea_no_fix();
    test_nmea_gnss_talker();
    test_nmea_non_nmea();
    test_nmea_merge();
    test_nmea_invalid_coord();

    /* ── NMEA UTC → epoch ─────────────────── */
    printf("\n═══ NMEA GNSS Timestamp ═══\n");
    test_nmea_utc_epoch_known();
    test_nmea_utc_epoch_1994();
    test_nmea_utc_epoch_subsecond();
    test_nmea_utc_rejects_garbage();
    test_nmea_rmc_sets_gnss_timestamp();
    test_nmea_gga_reuses_rmc_date();
    test_nmea_strict_fail_closed();
    test_nmea_freshness_and_strict_fields();
    test_nmea_timestamp_date_freshness();
    test_nmea_timestamp_epoch_gate();
    test_nmea_epoch_candidate_consistency();

    /* ── Summary ────────────────────────────── */
    printf("\n═══════════════════════════════════\n");
    printf("  Total: %d  ✅ Passed: %d  ❌ Failed: %d\n",
           g_passed + g_failed, g_passed, g_failed);
    printf("═══════════════════════════════════\n\n");

    return g_failed > 0 ? 1 : 0;
}
