/*
 * Deterministic safety fault evidence test.
 *
 * Covers the same primitives used by safety_control_node:
 *   1. a missed control heartbeat enters L1 with a degraded safety envelope;
 *   2. an opt-in raw-command timeout enters L3 and records emergency_stop.
 *
 * Optional CI artifact:
 *   build/bin/test_safety_fault_evidence --json-out out/safety_fault_evidence.json
 */

#include "degrade_ladder.h"
#include "health.h"
#include "safety_evidence.h"
#include "safety_fault_injection.h"
#include "clock_service.h"
#include <pthread.h>

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;

/* 合成时间轴跑到 178000ms，timebase guard 以真实 monotonic 墙钟为
 * 离谱未来锚：开机 <178s 的 CI runner 上合成时刻超墙钟+容忍窗被拒
 * （本地开机数天永不触发）。--wrap 把墙钟地板垫到合成轴之上并保持
 * 真实流逝，测试确定性与开机时长解耦；生产守卫语义不动。 */
#if defined(__ELF__)
uint64_t __real_clock_now_monotonic_wall_us(void);
uint64_t __wrap_clock_now_monotonic_wall_us(void) {
    static uint64_t offset_us;
    static int offset_set;
    uint64_t real_us = __real_clock_now_monotonic_wall_us();
    if (!offset_set) {
        const uint64_t floor_us = 300000ULL * 1000ULL;
        offset_us = real_us < floor_us ? floor_us - real_us : 0;
        offset_set = 1;
    }
    return real_us + offset_us;
}
#endif

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL: %s\n", message); \
        g_failures++; \
    } \
} while (0)

static cJSON* object_item(cJSON* parent, const char* key) {
    cJSON* item = cJSON_GetObjectItemCaseSensitive(parent, key);
    CHECK(item != NULL, key);
    return item;
}

static void test_missed_heartbeat_degrades(void) {
    degrade_supervisor_record_heartbeat("control_node", 1000);

    /* age=501ms starts the debounce window; 151ms later L1 is confirmed. */
    degrade_supervisor_tick(1501);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "heartbeat debounce must prevent immediate degradation");
    degrade_supervisor_tick(1652);

    const DegradeState* state = degrade_global_state();
    const DegradeAction action = degrade_layer_action();
    CHECK(state->degrade_level == DEGRADE_L1,
          "missed heartbeat must transition to L1");
    CHECK(state->degrade_reason == DEGRADE_REASON_CONTROL_TO,
          "control heartbeat must retain control timeout reason");
    CHECK(state->degrade_timestamp_ms == 1652,
          "transition timestamp must be the detection tick");
    CHECK(action.disable_lane_change && action.safety_margin >= 1.5,
          "L1 must expose a degraded safety envelope");
    /* 接口分权（R2）：心跳类禁止 recover_reason 一句话清掉。 */
    CHECK(!degrade_recover_reason(DEGRADE_REASON_CONTROL_TO, 1652),
          "heartbeat-class reason must refuse recover_reason (gate bypass)");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "refused heartbeat recovery leaves L1 untouched");
}

/*
 * L3-P2: watchdog 覆盖面与表容量。
 *
 * 两个真实缺陷的回归锁：
 *   1. DEGRADE_MAX_NODES 曾为 16，而默认 pipeline 有 19 个节点 —— 第 17 个起
 *      的心跳被 **静默丢弃**，运维侧看到的是"心跳都健康"的假绿。
 *   2. 感知链（sensor_model/perception/object_tracker）与 safety_control/
 *      behavior_planner 此前根本不上报心跳 → 掉线无人发现；且它们的超时会被
 *      reason_for_node 归成 control_timeout，指错层。
 */
static void test_watchdog_capacity_and_reasons(void) {
    /* 注意：恢复 API **不清** supervisor 节点表与心跳记录（旧 degrade_clear
     * 清零心跳表会让死节点永不超时，已删除），节点表只增不减。故本测试用
     * "注册前/后差值"而非绝对数量，才能与前序用例的残留解耦。 */
    const int before = degrade_supervisor_node_count();

    /* 装满一整条默认管线的节点数（19）+ 余量，全部必须被接纳。
     * 旧 cfg（16）下第 17 个起被静默丢弃 → 运维看到"心跳都健康"的假绿。 */
    char names[24][64];
    for (int i = 0; i < 24; i++) {
        snprintf(names[i], sizeof(names[i]), "cap_probe_%02d", i);
        degrade_supervisor_record_heartbeat(names[i], 1000);
    }
    const int added = degrade_supervisor_node_count() - before;
    CHECK(added == 24,
          "supervisor must accept 24 further nodes (default pipeline is 19; the old "
          "cap of 16 silently dropped the rest, leaving them invisibly unwatched)");
    CHECK(degrade_supervisor_node_count() <= DEGRADE_MAX_NODES,
          "node count must stay within DEGRADE_MAX_NODES");

    /* 感知链 / 安全闸门 / 决策层的关键节点必须都能注册（覆盖面回归锁）。 */
    const int before2 = degrade_supervisor_node_count();
    const char* critical[] = {
        "sensor_model_node", "perception_node", "object_tracker_node",
        "safety_control_node", "behavior_planner_node",
    };
    for (size_t i = 0; i < sizeof(critical) / sizeof(critical[0]); i++)
        degrade_supervisor_record_heartbeat(critical[i], 1000);
    /* 允许 fusion/planning/control 已被前序用例注册（表只增不减），故用 >=：
     * 关键是这些**感知链/安全闸门/决策层**节点必须都能进去。 */
    CHECK(degrade_supervisor_node_count() - before2 >=
              (int)(sizeof(critical) / sizeof(critical[0])),
          "every safety-critical node must fit in the watchdog table");

    /* 感知链超时必须报 sensor_timeout，而不是 control_timeout（指错层）。
     *
     * ⚠️ 判据取**第一个**超时节点的名字（degrade_ladder.c 的 reason_for_node），
     * 而节点表只增不减。故这里先让所有已注册节点的心跳都"新鲜"，只把
     * sensor_model_node 留成陈旧，才能确定性地验证映射。 */
    {
        /* 枚举全部已注册节点逐个刷新，再把 sensor_model 单独做旧。
         * 旧实现靠 degrade_clear 清零心跳表蒙混过关；现在心跳表不许清，
         * 必须真实刷新每个节点。 */
        DegradeNodeHealth nodes[DEGRADE_MAX_NODES];
        const int n = degrade_supervisor_node_health(nodes, DEGRADE_MAX_NODES, 1652);
        for (int i = 0; i < n; i++) {
            if (strcmp(nodes[i].name, "sensor_model_node") == 0) continue;
            degrade_supervisor_record_heartbeat(nodes[i].name, 1652);
        }
        /* sensor 心跳停在 1000（陈旧）；R2 心跳不回退，不许靠倒填时间造陈旧。 */
    }
    /* 时间轴必须单调：前序用例 tick 已到 1652，倒退 tick 会被时基守卫忽略。
     * sensor 心跳停在 1000，1652 时年龄 652 进入确认窗，1802 确认。 */
    degrade_supervisor_tick(1652);
    degrade_supervisor_tick(1802);
    CHECK(degrade_global_state()->degrade_reason == DEGRADE_REASON_SENSOR_TO,
          "perception-chain timeout must report sensor_timeout, not control_timeout");
    CHECK(strcmp(degrade_reason_name(DEGRADE_REASON_SENSOR_TO),
                 "sensor_timeout") == 0,
          "sensor timeout reason must have a stable published name");

    /* safety_control 掉线必须被判定为超时（它是最后一层保护）。 */
    CHECK(degrade_global_state()->degrade_level >= DEGRADE_L1,
          "safety_control silence must degrade — it is the last safety layer");
    CHECK(!degrade_recover_reason(DEGRADE_REASON_SENSOR_TO, 1802),
          "sensor timeout (heartbeat class) must refuse recover_reason");
    /* 合法恢复：全员新鲜 + 停稳门禁清心跳类。 */
    {
        DegradeNodeHealth nodes[DEGRADE_MAX_NODES];
        const int n = degrade_supervisor_node_health(nodes, DEGRADE_MAX_NODES, 1900);
        for (int i = 0; i < n; i++)
            degrade_supervisor_record_heartbeat(nodes[i].name, 1900);
    }
    CHECK(degrade_recover_stalled(1900),
          "stalled gate with fresh heartbeats clears heartbeat-class L1");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "capacity test must leave L0 behind");
}

static char* test_raw_command_timeout_evidence(void) {
    SafetyFaultInjection injection;
    safety_fault_injection_init(&injection, true, 500000);
    safety_fault_injection_start(&injection, 1000000);
    CHECK(!safety_fault_injection_drop_raw_command(&injection, 1499999),
          "fault must stay inactive before configured delay");
    CHECK(safety_fault_injection_drop_raw_command(&injection, 1500000),
          "fault must drop raw commands at configured delay");
    CHECK(injection.activated, "fault activation must latch");
    CHECK(!safety_raw_command_timeout_expired(3499999, 1500000, true, 2000000),
          "timeout must not trigger before 2s");
    CHECK(safety_raw_command_timeout_expired(3500001, 1500000, true, 2000000),
          "moving raw-command timeout must trigger after 2s");
    CHECK(!safety_raw_command_timeout_expired(3500001, 1500000, false, 2000000),
          "stopped vehicle must not trigger a raw-command timeout");

    degrade_set_level_at(DEGRADE_L3, DEGRADE_REASON_HEARTBEAT, 3500);
    const DegradeAction action = degrade_layer_action();
    CHECK(action.immediate_stop && action.mrm_stop && action.speed_limit == 0.0,
          "timeout L3 must require immediate stop");

    SafetyEvidence evidence = {
        .fault_id = "raw_cmd_timeout",
        .fault_type = "data_timeout",
        .component = "safety_control",
        .injected = true,
        .injected_at_us = 1500000,
        .detected_at_us = 3500001,
        .last_input_age_us = 2000001,
        .action = action,
        .command_throttle = 0.0,
        .command_brake = 1.0,
        .command_steer = 0.0,
    };
    char* json = safety_evidence_to_json(&evidence);
    CHECK(json != NULL, "evidence must serialize");
    if (!json) return NULL;

    cJSON* root = cJSON_Parse(json);
    CHECK(root != NULL, "evidence must be valid JSON");
    if (root) {
        cJSON* fault = object_item(root, "fault");
        cJSON* degrade = object_item(root, "degrade");
        cJSON* evidence_action = object_item(root, "action");
        CHECK(cJSON_IsNumber(object_item(root, "schema_version")) &&
                  object_item(root, "schema_version")->valueint == 1,
              "schema version must be v1");
        CHECK(cJSON_IsTrue(object_item(fault, "injected")),
              "evidence must identify injected fault");
        CHECK(cJSON_IsNumber(object_item(degrade, "level")) &&
                  object_item(degrade, "level")->valueint == DEGRADE_L3,
              "evidence must contain L3 transition");
        cJSON* name = object_item(evidence_action, "name");
        CHECK(cJSON_IsString(name) &&
                  strcmp(name->valuestring, "emergency_stop") == 0,
              "evidence must name emergency_stop action");
        cJSON* command = object_item(evidence_action, "command");
        CHECK(cJSON_IsNumber(object_item(command, "brake")) &&
                  object_item(command, "brake")->valuedouble == 1.0,
              "evidence must contain full brake command");
        cJSON_Delete(root);
    }
    return json;
}

/* ── 恢复门禁回归（③ 第一刀） ─────────────────────────────────────
 * 旧缺陷：degrade_clear 清零心跳表 → 死节点永不超时；心跳健康 3s
 * 一刀切清掉 collision/localization 的 L2/L3；control 停稳无条件
 * clear L3。以下用例逐条锁死新语义。时间轴单调递增（tick 时基守卫
 * 会忽略倒退的 now_ms）。 */

static void refresh_all_heartbeats(int64_t now_ms, const char* except_name) {
    DegradeNodeHealth nodes[DEGRADE_MAX_NODES];
    const int n = degrade_supervisor_node_health(nodes, DEGRADE_MAX_NODES, now_ms);
    for (int i = 0; i < n; i++) {
        if (!nodes[i].seen) continue;  /* 期望缺席条目不许被 helper 刷活 */
        if (except_name && strcmp(nodes[i].name, except_name) == 0) continue;
        degrade_supervisor_record_heartbeat(nodes[i].name, now_ms);
    }
}

/* 稠密健康观测：每 250ms 刷新心跳 + tick（间隔 < DEGRADE_TICK_MAX_GAP_MS）。
 * R3 起"持续健康"必须有观测密度，稀疏 tick 只比首尾时间戳不再算数，
 * 旧用例的单 tick 跨 3s 写法全部改走这里。 */
static void tick_healthy_dense(int64_t from_ms, int64_t to_ms) {
    for (int64_t t = from_ms + 250; t <= to_ms; t += 250) {
        refresh_all_heartbeats(t, NULL);
        degrade_supervisor_tick(t);
    }
    if ((to_ms - from_ms) % 250 != 0) {
        refresh_all_heartbeats(to_ms, NULL);
        degrade_supervisor_tick(to_ms);
    }
}

static void test_dead_node_still_times_out_after_recovery(void) {
    /* control 在 10000 后死亡：10600 进入确认窗，10760 确认 L1。 */
    refresh_all_heartbeats(10000, NULL);
    refresh_all_heartbeats(10600, "control_node");
    degrade_supervisor_tick(10600);
    refresh_all_heartbeats(10760, "control_node");
    degrade_supervisor_tick(10760);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "dead control node must degrade to L1");

    /* 心跳类不许 recover_reason 清，死节点更不许被停稳门禁清：
     * 心跳表原样保留，control 仍死就一直降级。旧 degrade_clear
     * 清零心跳表后这里永远 L0。 */
    CHECK(!degrade_recover_reason(DEGRADE_REASON_CONTROL_TO, 10760),
          "heartbeat-class recover_reason refused");
    refresh_all_heartbeats(10800, "control_node");
    CHECK(!degrade_recover_stalled(10800),
          "stalled gate refuses while control heartbeat is stale");
    degrade_supervisor_tick(10800);
    CHECK(degrade_global_state()->degrade_level >= DEGRADE_L1,
          "dead node stays degraded — heartbeat table not cleared");

    /* 正常恢复路径：control 复活，全员健康持续 >3s 后自动恢复。 */
    refresh_all_heartbeats(10900, NULL);
    degrade_supervisor_tick(10900);
    tick_healthy_dense(10900, 14000);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "heartbeat-class L1 must auto-recover after 3s all-healthy");
}

static void test_collision_not_cleared_by_heartbeat_health(void) {
    refresh_all_heartbeats(20000, NULL);
    degrade_set_level_at(DEGRADE_L2, DEGRADE_REASON_COLLISION, 20000);
    degrade_set_level_at(DEGRADE_L1, DEGRADE_REASON_CONTROL_TO, 20000);
    degrade_supervisor_tick(20000);
    tick_healthy_dense(20000, 23100);
    /* 心跳类 L1 被自动恢复，collision L2 必须原样保留。 */
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L2,
          "collision L2 must survive heartbeat-health auto-recovery");
    CHECK(degrade_global_state()->degrade_reason == DEGRADE_REASON_COLLISION,
          "remaining reason must be collision");
    /* 停稳（MRM 完成）是 collision 的显式恢复条件。 */
    CHECK(degrade_recover_stalled(23100),
          "stalled recovery must clear collision after MRM completes");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "stalled recovery returns to L0");
}

static void test_localization_recovery_gate(void) {
    refresh_all_heartbeats(24000, NULL);
    degrade_set_level_at(DEGRADE_L2, DEGRADE_REASON_LOCALIZATION, 24000);
    degrade_supervisor_tick(24000);
    tick_healthy_dense(24000, 27100);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L2,
          "localization L2 must not be cleared by heartbeat health");
    CHECK(!degrade_recover_stalled(27100),
          "stalled recovery must refuse localization — stopping does not "
          "prove localization recovered");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L2,
          "refused stalled recovery leaves level untouched");
    CHECK(degrade_recover_reason(DEGRADE_REASON_LOCALIZATION, 27100),
          "fusion owner recovery clears localization");
    CHECK(!degrade_recover_reason(DEGRADE_REASON_LOCALIZATION, 27100),
          "recovering an inactive reason returns false");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "localization recovery returns to L0");
}

static void test_l3_recovery_gate(void) {
    refresh_all_heartbeats(28000, NULL);
    degrade_set_level_at(DEGRADE_L3, DEGRADE_REASON_HEARTBEAT, 28000);
    degrade_supervisor_tick(28000);
    tick_healthy_dense(28000, 31100);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L3,
          "L3 must not auto-recover on heartbeat health alone");

    /* 有死节点时停稳恢复被拒：停稳不清死节点。 */
    refresh_all_heartbeats(32000, "control_node");
    CHECK(!degrade_recover_stalled(32000),
          "stalled recovery must refuse while a node heartbeat is stale");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L3,
          "refused L3 stalled recovery leaves L3 untouched");

    /* 全员新鲜 + 停稳 → L3 显式恢复。 */
    refresh_all_heartbeats(32100, NULL);
    CHECK(degrade_recover_stalled(32100),
          "stalled recovery with fresh heartbeats clears heartbeat L3");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "L3 stalled recovery returns to L0");

    /* manual L3 停稳也不清，只能显式恢复。 */
    degrade_set_level_at(DEGRADE_L3, DEGRADE_REASON_MANUAL, 33000);
    CHECK(!degrade_recover_stalled(33000),
          "stalled recovery must refuse manual L3");
    CHECK(degrade_recover_reason(DEGRADE_REASON_MANUAL, 33000),
          "manual L3 explicit recovery");
}

static void test_healthy_since_not_residual(void) {
    /* 旧 bug：healthy_since 是 tick 内 static，恢复后残留，下一次降级
     * 因"已健康 >3s"被立即清掉。 */
    refresh_all_heartbeats(34000, NULL);
    degrade_set_level_at(DEGRADE_L1, DEGRADE_REASON_CONTROL_TO, 34000);
    degrade_supervisor_tick(34000);
    tick_healthy_dense(34000, 37300);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "first degrade auto-recovers after 3s healthy window");
    /* 立刻再降级：必须重新攒满 3s 健康窗，不许吃残留。 */
    degrade_set_level_at(DEGRADE_L1, DEGRADE_REASON_CONTROL_TO, 37400);
    refresh_all_heartbeats(37400, NULL);
    degrade_supervisor_tick(37400);
    tick_healthy_dense(37400, 39200);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "second degrade must not be instantly cleared by residual "
          "healthy_since");
    tick_healthy_dense(39200, 40500);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "second degrade auto-recovers after a fresh 3s healthy window");
}

/* ── R2 回归：时基守卫双向 / latch 复位 / 通用 reason / 快照 ──────
 * 两席 8.4/8.4 硬伤：H1 HEARTBEAT L3 latch 一生一次；H2 时基守卫
 * 只有 tick 有，recover_stalled(0) 探针可绕新鲜度门禁。时间轴接
 * healthy_since 用例之后单调递增（>40500）。 */
static void test_timebase_guard_bidirectional(void) {
    refresh_all_heartbeats(41000, NULL);
    degrade_set_level_at(DEGRADE_L3, DEGRADE_REASON_HEARTBEAT, 41000);
    degrade_supervisor_tick(41000);
    const int64_t rejects_before = degrade_timebase_reject_count();

    /* 可靠性席探针原样：过去 now 停稳恢复必须被拒，等级不动。 */
    CHECK(!degrade_recover_stalled(0),
          "recover_stalled(0) past-now probe must be rejected");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L3,
          "past-now probe leaves L3 untouched");
    /* 未来 now 超容忍窗同样拒绝。 */
    CHECK(!degrade_recover_stalled(46000),
          "recover_stalled future-now beyond skew window must be rejected");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L3,
          "future-now probe leaves L3 untouched");
    CHECK(degrade_timebase_reject_count() >= rejects_before + 2,
          "timebase rejections are counted (observable)");
    /* 非心跳类 recover_reason 同样过守卫。 */
    degrade_set_level_at(DEGRADE_L2, DEGRADE_REASON_COLLISION, 41000);
    CHECK(!degrade_recover_reason(DEGRADE_REASON_COLLISION, 0),
          "recover_reason past-now must be rejected");
    CHECK(degrade_recover_reason(DEGRADE_REASON_COLLISION, 41000),
          "recover_reason with sane now still works");

    /* 合法停稳恢复仍通。 */
    refresh_all_heartbeats(41100, NULL);
    CHECK(degrade_recover_stalled(41100),
          "sane stalled recovery clears heartbeat L3");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "timebase guard test leaves L0");

    /* 容忍窗内未来心跳：年龄为负按不新鲜，停稳门禁拒绝。 */
    degrade_supervisor_record_heartbeat("control_node", 41800);
    {
        DegradeNodeHealth nodes[DEGRADE_MAX_NODES];
        const int n = degrade_supervisor_node_health(nodes, DEGRADE_MAX_NODES, 41100);
        int64_t control_age = 0;
        for (int i = 0; i < n; i++)
            if (strcmp(nodes[i].name, "control_node") == 0)
                control_age = nodes[i].age_ms;
        CHECK(control_age == -700,
              "future heartbeat age is reported negative, not clamped to 0");
    }
    degrade_set_level_at(DEGRADE_L3, DEGRADE_REASON_HEARTBEAT, 41100);
    refresh_all_heartbeats(41100, "control_node");
    CHECK(!degrade_recover_stalled(41100),
          "negative-age (future) heartbeat counts as not fresh");
    /* 离谱未来心跳（误接 epoch 量级）钳制到守卫参考并计数（R4：
     * 旧版钳参考+容忍窗，存入未来值 wedge 新鲜度 1s）。已存的
     * 容忍窗内未来心跳 (41800) 不被覆盖，年龄保持 -700。 */
    {
        const int64_t before = degrade_timebase_reject_count();
        degrade_supervisor_record_heartbeat("control_node", 1799999999999LL);
        CHECK(degrade_timebase_reject_count() == before + 1,
              "absurd future heartbeat is clamped and counted once");
        DegradeNodeHealth nodes[DEGRADE_MAX_NODES];
        const int n = degrade_supervisor_node_health(nodes, DEGRADE_MAX_NODES, 41100);
        int64_t control_age = 0;
        for (int i = 0; i < n; i++)
            if (strcmp(nodes[i].name, "control_node") == 0)
                control_age = nodes[i].age_ms;
        CHECK(control_age == -700,
              "absurd heartbeat clamped to ref, stored heartbeat kept");
    }
    refresh_all_heartbeats(42100, NULL);
    CHECK(degrade_recover_stalled(42100),
          "after heartbeats refresh, recovery works");
}

static void test_generic_node_reason(void) {
    /* safety_control 掉线报 node_timeout，不再错报 control_timeout。 */
    refresh_all_heartbeats(43000, "safety_control_node");
    degrade_supervisor_tick(43000);
    refresh_all_heartbeats(43200, "safety_control_node");
    degrade_supervisor_tick(43200);
    CHECK(degrade_global_state()->degrade_level >= DEGRADE_L1,
          "safety_control silence degrades");
    CHECK(degrade_global_state()->degrade_reason == DEGRADE_REASON_NODE_TO,
          "generic node timeout uses NODE_TO, not control_timeout");
    CHECK(strcmp(degrade_reason_name(DEGRADE_REASON_NODE_TO),
                 "node_timeout") == 0,
          "node_timeout has a stable published name");
    refresh_all_heartbeats(43300, NULL);
    degrade_supervisor_tick(43300);
    tick_healthy_dense(43300, 46400);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "generic node timeout auto-recovers on heartbeat health");
}

static void test_raw_cmd_watchdog_latch_reset(void) {
    /* H1 回归：超时→L3→数据流恢复→再超时→再 L3（旧 latch 一生一次）。 */
    SafetyRawCmdWatchdog wd;
    safety_raw_cmd_watchdog_init(&wd, 1000000);
    CHECK(!safety_raw_cmd_watchdog_check(&wd, 3000000, true, 2000000),
          "watchdog must not fire at exactly timeout");
    CHECK(safety_raw_cmd_watchdog_check(&wd, 3000001, true, 2000000),
          "first moving timeout fires L3");
    CHECK(!safety_raw_cmd_watchdog_check(&wd, 4000000, true, 2000000),
          "same episode does not re-fire");
    /* 数据流恢复复位。 */
    safety_raw_cmd_watchdog_on_message(&wd, 4500000);
    CHECK(!safety_raw_cmd_watchdog_check(&wd, 6500000, true, 2000000),
          "resumed flow resets the timeout clock");
    CHECK(safety_raw_cmd_watchdog_check(&wd, 6500001, true, 2000000),
          "second timeout after resume fires L3 again (latch reset)");
    /* 停稳恢复复位：恢复后再带速无 cmd 重新触发。 */
    safety_raw_cmd_watchdog_on_recovered(&wd);
    CHECK(safety_raw_cmd_watchdog_check(&wd, 6500002, true, 2000000),
          "after stall recovery, still-moving timeout re-fires");
    safety_raw_cmd_watchdog_on_recovered(&wd);
    CHECK(!safety_raw_cmd_watchdog_check(&wd, 9000000, false, 2000000),
          "stopped vehicle never fires raw-command timeout");
}

static void test_projection_snapshot(void) {
    degrade_set_level_at(DEGRADE_L2, DEGRADE_REASON_COLLISION, 47000);
    DegradeState snap;
    degrade_snapshot(&snap);
    CHECK(snap.degrade_level == DEGRADE_L2 &&
          snap.degrade_reason == DEGRADE_REASON_COLLISION &&
          (snap.projection_seq & 1) == 0,
          "snapshot returns a consistent even-seq projection");
    CHECK(degrade_recover_reason(DEGRADE_REASON_COLLISION, 47000),
          "collision owner recovery");
    degrade_snapshot(&snap);
    CHECK(snap.degrade_level == DEGRADE_L0 &&
          snap.degrade_reason == DEGRADE_REASON_NONE,
          "snapshot reflects recovery consistently");
}

/* ── R3 回归：稀疏 tick / 棘轮毒化 / 并发快照 ───────────────────
 * 两席 8.6/8.7 硬伤：时基守卫可 +1000ms 步进棘轮毒化、投影快照
 * 多写者撕裂、稀疏 tick 绕过持续健康窗。时间轴接 snapshot 用例
 * (47000) 之后；棘轮用例用真实墙钟，必须是最后一个 degrade 用例
 * （守卫参考推进到真实墙钟后合成时间轴全部成过去）。 */
static void test_sparse_tick_resets_healthy_window(void) {
    refresh_all_heartbeats(48000, NULL);
    degrade_set_level_at(DEGRADE_L1, DEGRADE_REASON_CONTROL_TO, 48000);
    degrade_supervisor_tick(48000);  /* 健康窗起点观测一次 */

    /* 倒退 tick / 过去心跳被忽略且计数出声（守卫可观测）。 */
    const int64_t rejects_before = degrade_timebase_reject_count();
    degrade_supervisor_tick(47000);
    degrade_supervisor_record_heartbeat("control_node", 47000);
    CHECK(degrade_timebase_reject_count() == rejects_before + 2,
          "past tick and past heartbeat are ignored and counted");

    /* 可靠性席探针原样：monitor 停摆 10s（期间节点状态未知），末尾
     * 一帧新鲜心跳 + 一次 tick 不许自动恢复——持续健康无观测密度。 */
    refresh_all_heartbeats(58000, NULL);
    degrade_supervisor_tick(58000);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "sparse tick must not auto-recover: sustained health needs "
          "observation density, not just first/last timestamps");

    /* 稠密观测满 3s 后正常恢复。 */
    tick_healthy_dense(58000, 61250);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "dense healthy observation recovers after sparse reset");
}

static void* snapshot_writer(void* arg) {
    (void)arg;
    for (int i = 0; i < 20000; i++) {
        degrade_set_level_at(DEGRADE_L2, DEGRADE_REASON_COLLISION, 62000);
        degrade_recover_reason(DEGRADE_REASON_COLLISION, 62000);
    }
    return NULL;
}

static void* snapshot_reader(void* arg) {
    int* torn = (int*)arg;
    for (int i = 0; i < 20000; i++) {
        DegradeState snap;
        degrade_snapshot(&snap);
        bool consistent =
            (snap.degrade_level == DEGRADE_L0 &&
             snap.degrade_reason == DEGRADE_REASON_NONE &&
             snap.l1_safety_margin == 1.0 && snap.l1_speed_limit == 0.0) ||
            (snap.degrade_level == DEGRADE_L2 &&
             snap.degrade_reason == DEGRADE_REASON_COLLISION &&
             snap.l1_safety_margin == 2.0 && snap.l1_speed_limit == 3.0 &&
             snap.l1_disable_lane_change == 1);
        if (!consistent) (*torn)++;
    }
    return NULL;
}

static void test_snapshot_multi_writer_consistent(void) {
    /* 多写者交错 set/recover + 多读者 snapshot：每组字段必须同代。
     * 旧 projection_seq 奇偶门在此形态下可回到偶数而字段跨代。 */
    pthread_t writers[4], readers[4];
    int torn[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; i++)
        pthread_create(&writers[i], NULL, snapshot_writer, NULL);
    for (int i = 0; i < 4; i++)
        pthread_create(&readers[i], NULL, snapshot_reader, &torn[i]);
    for (int i = 0; i < 4; i++) pthread_join(writers[i], NULL);
    for (int i = 0; i < 4; i++) pthread_join(readers[i], NULL);
    int torn_total = torn[0] + torn[1] + torn[2] + torn[3];
    CHECK(torn_total == 0,
          "snapshot never returns a torn cross-generation projection");
    degrade_recover_reason(DEGRADE_REASON_COLLISION, 62000);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "concurrency test leaves L0");
}

/* ── R4 回归：停稳陈旧表 / 稀疏门相对周期 ────────────────────
 * 两席 8.8/8.8 硬伤：停稳恢复只查空表不查陈旧表（tick 没跑过时
 * 死节点在场 collision 照清）、稀疏门 500ms 与 embedded 1Hz tick
 * 未对账（自动恢复永死）。时间轴接并发快照用例 (62000) 之后。 */
static void test_stalled_recovery_refuses_stale_table(void) {
    refresh_all_heartbeats(63000, NULL);
    degrade_set_level_at(DEGRADE_L2, DEGRADE_REASON_COLLISION, 63000);

    /* 可靠性席探针原样：control 心跳后死亡 10s、期间只有其它节点
     * 心跳、tick 未跑（无心跳类记账），停稳恢复不许清 collision。 */
    refresh_all_heartbeats(73000, "control_node");
    CHECK(!degrade_recover_stalled(73000),
          "stalled recovery must refuse while a dead node is in the "
          "heartbeat table, even with no heartbeat-class accounting");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L2,
          "refused stalled recovery leaves collision L2 untouched");

    /* 全员新鲜后停稳恢复正常通。 */
    refresh_all_heartbeats(73100, NULL);
    CHECK(degrade_recover_stalled(73100),
          "stalled recovery works once every heartbeat is fresh");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "stalled recovery returns to L0 with a fresh table");
}

static void test_sparse_gate_relative_to_declared_period(void) {
    /* 声明周期 → 有效门：1Hz 声明门 2000ms；单所有者——异值重声明
     * 拒绝且原声明保留，同值幂等；清除后超大声明封顶。 */
    CHECK(degrade_supervisor_declare_tick_period_ms(1000) == 2000,
          "1Hz declared period gives a 2000ms sparse gate");
    CHECK(degrade_supervisor_declare_tick_period_ms(5000) == -1,
          "conflicting redeclare is rejected (single owner)");
    CHECK(degrade_supervisor_declared_tick_period_ms() == 1000,
          "rejected redeclare keeps the original declaration");
    CHECK(degrade_supervisor_declare_tick_period_ms(1000) == 2000,
          "same-value redeclare is idempotent");
    CHECK(degrade_supervisor_declare_tick_period_ms(0) ==
              DEGRADE_TICK_MAX_GAP_MS,
          "owner clears the declaration");
    CHECK(degrade_supervisor_declared_tick_period_ms() == 0,
          "cleared declaration reads back as undeclared");
    CHECK(degrade_supervisor_declare_tick_period_ms(100000) ==
              2 * DEGRADE_TICK_PERIOD_MAX_MS,
          "absurd declared period is capped");
    CHECK(degrade_supervisor_declare_tick_period_ms(0) ==
              DEGRADE_TICK_MAX_GAP_MS,
          "clear capped declaration before the recovery scenario");
    CHECK(degrade_supervisor_declare_tick_period_ms(1000) == 2000,
          "re-declare 1Hz period for the recovery scenario");

    /* embedded 1Hz tick：间隔 1000ms 是正常周期不是稀疏，健康满
     * 3s 窗后自动恢复（旧版门 500ms 下每 tick 重置、永不恢复）。 */
    refresh_all_heartbeats(74000, NULL);
    degrade_set_level_at(DEGRADE_L1, DEGRADE_REASON_CONTROL_TO, 74000);
    degrade_supervisor_tick(74000);
    for (int64_t t = 75000; t <= 76000; t += 1000) {
        refresh_all_heartbeats(t, NULL);
        degrade_supervisor_tick(t);
    }
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "1Hz ticks inside the healthy window do not recover early");
    /* R6：跨度达到名义窗即恢复（>=），1Hz 四次观测
     * 74000/75000/76000/77000 满 3s 窗恢复，有效窗=名义窗。 */
    refresh_all_heartbeats(77000, NULL);
    degrade_supervisor_tick(77000);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "1Hz tick auto-recovers at exactly the nominal healthy window");

    /* 声明不废稀疏防护：1Hz 声明下停摆 10s 仍重置健康窗。 */
    degrade_set_level_at(DEGRADE_L1, DEGRADE_REASON_CONTROL_TO, 78000);
    degrade_supervisor_tick(78000);
    refresh_all_heartbeats(88000, NULL);
    degrade_supervisor_tick(88000);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "10s stall still resets the healthy window under a 1Hz "
          "declared period");
    for (int64_t t = 89000; t <= 92000; t += 1000) {
        refresh_all_heartbeats(t, NULL);
        degrade_supervisor_tick(t);
    }
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "1Hz ticks recover again after the stall reset");

    CHECK(degrade_supervisor_declare_tick_period_ms(0) ==
              DEGRADE_TICK_MAX_GAP_MS,
          "clearing the declaration restores the default sparse gate");
}

/* R5 回归：0.2Hz 观测密度。周期 5s 长于恢复窗 3s，首尾两 tick
 * 跨度 5s 只是 2 次观测，不许靠端点时间戳自动恢复；观测攒够
 * DEGRADE_RECOVERY_MIN_OBSERVATIONS 次才恢复。同 now 重复 tick
 * 不是新观测，不许靠重复调用攒数。时间轴接 92000 之后。 */
static void test_low_frequency_observation_density(void) {
    CHECK(degrade_supervisor_declare_tick_period_ms(5000) == 6000,
          "0.2Hz declared period gives a capped 6000ms sparse gate");
    refresh_all_heartbeats(100000, NULL);
    degrade_set_level_at(DEGRADE_L1, DEGRADE_REASON_CONTROL_TO, 100000);
    degrade_supervisor_tick(100000);            /* 观测 1 */
    refresh_all_heartbeats(105000, NULL);
    degrade_supervisor_tick(105000);            /* 观测 2，跨度 5s > 3s 窗 */
    for (int i = 0; i < 5; i++)
        degrade_supervisor_tick(105000);        /* 同 now 重复 tick 不计数 */
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "0.2Hz endpoints alone (2 observations) do not auto-recover");
    refresh_all_heartbeats(110000, NULL);
    degrade_supervisor_tick(110000);            /* 观测 3 */
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "3 observations still below the density floor");
    refresh_all_heartbeats(115000, NULL);
    degrade_supervisor_tick(115000);            /* 观测 4，密度达标 */
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "0.2Hz recovers once enough healthy observations accumulate");
    CHECK(degrade_supervisor_declare_tick_period_ms(0) ==
              DEGRADE_TICK_MAX_GAP_MS,
          "clear 0.2Hz declaration");
}


/* R6 回归：观测分布 / 声明身份 / 期望节点注册表。
 * 两席 8.9/8.9 一般级：计数观测可簇集、声明清除无身份、
 * 期望节点缺席不可见。时间轴接 115000 之后、真实墙钟用例之前。 */
static void test_observation_distribution_and_declaration_identity(void) {
    /* 簇集攒数不算分布：窗首 4 tick 簇在 3ms 内只计数 1 次，
     * 窗尾单个端点补不满，分布观测攒够才恢复。 */
    CHECK(degrade_supervisor_declare_tick_period_ms(5000) == 6000,
          "cluster test declares 0.2Hz period for a wide sparse gate");
    refresh_all_heartbeats(120000, NULL);
    degrade_set_level_at(DEGRADE_L1, DEGRADE_REASON_CONTROL_TO, 120000);
    degrade_supervisor_tick(120000);
    degrade_supervisor_tick(120001);
    degrade_supervisor_tick(120002);
    degrade_supervisor_tick(120003);
    refresh_all_heartbeats(123500, NULL);
    degrade_supervisor_tick(123500);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "clustered observations plus one endpoint do not recover");
    refresh_all_heartbeats(124000, NULL);
    degrade_supervisor_tick(124000);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "3 distributed observations still below the density floor");
    refresh_all_heartbeats(124500, NULL);
    degrade_supervisor_tick(124500);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "distributed observations recover once density is met");
    CHECK(degrade_supervisor_declare_tick_period_ms(0) ==
              DEGRADE_TICK_MAX_GAP_MS,
          "clear cluster-test declaration");

    /* 声明身份：token 所有者清不掉被无身份清除、被拒者无 token。 */
    int64_t gate = 0;
    uint64_t token_a =
        degrade_supervisor_claim_tick_period_ms(1000, &gate);
    CHECK(token_a != 0 && gate == 2000, "owner claim succeeds");
    CHECK(degrade_supervisor_declare_tick_period_ms(0) == -1,
          "identity-less clear cannot release a token-owned declaration");
    CHECK(degrade_supervisor_declared_tick_period_ms() == 1000,
          "token-owned declaration survives identity-less clear");
    CHECK(!degrade_supervisor_release_tick_period_ms(999999),
          "unknown token cannot release the declaration");
    CHECK(degrade_supervisor_claim_tick_period_ms(5000, NULL) == 0,
          "conflicting claim is rejected without a token");
    uint64_t token_b =
        degrade_supervisor_claim_tick_period_ms(1000, NULL);
    CHECK(token_b != 0 && token_b != token_a,
          "same-value second claim gets its own token");
    CHECK(degrade_supervisor_release_tick_period_ms(token_a),
          "owner releases its own share");
    CHECK(degrade_supervisor_declared_tick_period_ms() == 1000,
          "declaration survives while another owner holds it");
    CHECK(degrade_supervisor_release_tick_period_ms(token_b),
          "last owner release succeeds");
    CHECK(degrade_supervisor_declared_tick_period_ms() == 0,
          "declaration cleared after last owner releases");
    CHECK(!degrade_supervisor_release_tick_period_ms(token_b),
          "double release is refused");

    /* 旧式声明与 token claim 互操作：旧式清只清自己那份。 */
    CHECK(degrade_supervisor_declare_tick_period_ms(1000) == 2000,
          "legacy declare still works");
    uint64_t token_c =
        degrade_supervisor_claim_tick_period_ms(1000, NULL);
    CHECK(token_c != 0, "token claim joins legacy declaration");
    CHECK(degrade_supervisor_declare_tick_period_ms(0) == 2000,
          "legacy clear releases only the legacy share");
    CHECK(degrade_supervisor_declared_tick_period_ms() == 1000,
          "token share keeps the declaration alive");
    CHECK(degrade_supervisor_release_tick_period_ms(token_c),
          "token release after legacy clear succeeds");
    CHECK(degrade_supervisor_declared_tick_period_ms() == 0,
          "declaration fully cleared");
}

static void test_expected_node_registry(void) {
    /* 期望缺席可见判死：ghost 从未上报，宽限内不降级，宽限后
     * 同阈值超时确认 L1；重登记不续宽限。 */
    CHECK(!degrade_supervisor_expect_node("", 130000),
          "empty expected name rejected");
    CHECK(!degrade_supervisor_expect_node(
              "this_name_is_far_too_long_for_the_table", 130000),
          "overlong expected name rejected");
    refresh_all_heartbeats(130000, NULL);
    CHECK(degrade_supervisor_expect_node("ghost_node", 130000),
          "expected node registers");
    CHECK(degrade_supervisor_expect_node("ghost_node", 134000),
          "re-expect is idempotent");
    refresh_all_heartbeats(134000, NULL);
    degrade_supervisor_tick(134000);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "expected absence inside startup grace does not degrade");
    refresh_all_heartbeats(135700, NULL);
    degrade_supervisor_tick(135700);  /* 宽限后缺席 700ms 进确认窗 */
    refresh_all_heartbeats(135900, NULL);
    degrade_supervisor_tick(135900);  /* 确认满 150ms */
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "never-started expected node degrades after grace+confirm");
    CHECK(degrade_global_state()->degrade_reason ==
              DEGRADE_REASON_NODE_TO,
          "expected absence reports node_timeout");
    /* 停稳门禁：期望缺席不新鲜，collision 也不许靠停稳清。 */
    degrade_set_level_at(DEGRADE_L2, DEGRADE_REASON_COLLISION, 135900);
    refresh_all_heartbeats(135900, NULL);
    CHECK(!degrade_recover_stalled(135900),
          "stalled recovery refuses while an expected node is absent");
    CHECK(degrade_recover_reason(DEGRADE_REASON_COLLISION, 135900),
          "collision owner recovery still works");
    /* ghost 上报后健康窗自动恢复心跳类 L1。 */
    degrade_supervisor_record_heartbeat("ghost_node", 136000);
    tick_healthy_dense(136000, 139500);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "expected node arrival plus healthy window recovers");

    /* 期望缺席失联 L2 + 撤销登记后可恢复。 */
    CHECK(degrade_supervisor_expect_node("ghost2_node", 140000),
          "second expected node registers");
    refresh_all_heartbeats(147100, NULL);
    degrade_supervisor_tick(147100);  /* 宽限后缺席 2100ms > 失联阈值 */
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L2,
          "long-absent expected node is lost (L2)");
    CHECK(!degrade_recover_stalled(147100),
          "stalled recovery refuses while expected node is lost");
    CHECK(degrade_supervisor_unexpect_node("ghost2_node"),
          "unexpect removes the absent entry");
    CHECK(!degrade_supervisor_unexpect_node("ghost2_node"),
          "double unexpect is refused");
    tick_healthy_dense(147100, 150500);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "healthy window recovers after unexpect");
    CHECK(degrade_supervisor_unexpect_node("ghost_node"),
          "unexpect of a seen node keeps its heartbeat record");
}

static void test_expected_grace_periodic_tick_and_ownership(void) {
    /* R7 硬伤一：宽限内周期 tick（真实 monitor 形态）不判死。
     * 旧版负年龄进 age<0 超时分支，t=+250ms 即 L1。 */
    refresh_all_heartbeats(151000, NULL);
    uint64_t tok_a =
        degrade_supervisor_claim_expected_node("ghost_own", 151000);
    uint64_t tok_b =
        degrade_supervisor_claim_expected_node("ghost_own", 151000);
    CHECK(tok_a != 0 && tok_b != 0 && tok_a != tok_b,
          "two owners claim the same expected node with own tokens");
    for (int64_t t = 151250; t <= 156000; t += 250) {
        refresh_all_heartbeats(t, NULL);
        degrade_supervisor_tick(t);
        CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
              "periodic tick inside startup grace never degrades");
    }
    /* 停稳门禁宽限内仍不新鲜（口径不放宽）：collision 不许停稳清。 */
    degrade_set_level_at(DEGRADE_L2, DEGRADE_REASON_COLLISION, 156000);
    refresh_all_heartbeats(156000, NULL);
    CHECK(!degrade_recover_stalled(156000),
          "stalled recovery still refuses inside grace (absent=not fresh)");
    CHECK(degrade_recover_reason(DEGRADE_REASON_COLLISION, 156000),
          "collision owner recovery still works inside grace");
    /* 宽限后缺席超超时阈值+确认窗才 L1。 */
    refresh_all_heartbeats(156700, NULL);
    degrade_supervisor_tick(156700);
    refresh_all_heartbeats(156900, NULL);
    degrade_supervisor_tick(156900);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "absent expected node degrades after grace+timeout+confirm");
    /* R7 硬伤二：无身份 unexpect 摘不掉 token 所有者的登记。 */
    CHECK(!degrade_supervisor_unexpect_node("ghost_own"),
          "legacy unexpect cannot remove token-owned registration");
    CHECK(!degrade_supervisor_release_expected_node("other_node", tok_a),
          "token cannot release a different node");
    CHECK(degrade_supervisor_release_expected_node("ghost_own", tok_a),
          "first owner releases its share");
    refresh_all_heartbeats(157100, NULL);
    degrade_supervisor_tick(157100);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "registration survives while second owner holds it");
    CHECK(degrade_supervisor_release_expected_node("ghost_own", tok_b),
          "last owner release succeeds");
    CHECK(!degrade_supervisor_release_expected_node("ghost_own", tok_b),
          "double release is refused");
    tick_healthy_dense(157100, 160500);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "healthy window recovers after last owner releases");

    /* 旧式份额与 token 份额互操作：旧式撤销只清自己那份。 */
    refresh_all_heartbeats(161000, NULL);
    CHECK(degrade_supervisor_expect_node("ghost_mix", 161000),
          "legacy expect registers");
    uint64_t tok_c =
        degrade_supervisor_claim_expected_node("ghost_mix", 161000);
    CHECK(tok_c != 0, "token claim joins legacy registration");
    CHECK(degrade_supervisor_unexpect_node("ghost_mix"),
          "legacy unexpect releases only the legacy share");
    refresh_all_heartbeats(166700, NULL);
    degrade_supervisor_tick(166700);
    refresh_all_heartbeats(166900, NULL);
    degrade_supervisor_tick(166900);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "token share keeps absent node watched after legacy unexpect");
    CHECK(degrade_supervisor_release_expected_node("ghost_mix", tok_c),
          "token release after legacy unexpect succeeds");
    tick_healthy_dense(166900, 170300);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "healthy window recovers after mixed shares released");
}

static void test_auto_recovery_presence_and_registration_past(void) {
    /* R8 硬伤：自动恢复健康窗须在场证明。心跳类 L1 在账、期望
     * 节点宽限内从未上报时，旧版 timeout/lost 同为零，健康窗
     * 照样累计满 3s 自动清 L1——宽限窗口成假健康通道。 */
    refresh_all_heartbeats(171000, NULL);
    uint64_t tok =
        degrade_supervisor_claim_expected_node("ghost_recover", 171000);
    CHECK(tok != 0, "expected node claims for presence test");
    degrade_set_level_at(DEGRADE_L1, DEGRADE_REASON_NODE_TO, 171000);
    for (int64_t t = 171250; t <= 174500; t += 250) {
        refresh_all_heartbeats(t, NULL);
        degrade_supervisor_tick(t);
        CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
              "absent expected node inside grace blocks auto-recovery");
    }
    /* ghost 上报后在场证明成立，健康窗满后照常自动恢复。 */
    degrade_supervisor_record_heartbeat("ghost_recover", 174500);
    tick_healthy_dense(174500, 178000);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "auto-recovery resumes once expected node reports");
    CHECK(degrade_supervisor_release_expected_node("ghost_recover", tok),
          "presence-test token releases");

    /* R8 一般级：登记时刻过去向。参考已推进到 178000 后以
     * 100000 登记，旧版接受且宽限预过期、首 tick 直接 L2。 */
    CHECK(degrade_supervisor_claim_expected_node("ghost_recover", 100000) == 0,
          "claim with past registration time is rejected");
    CHECK(!degrade_supervisor_expect_node("ghost_recover", 100000),
          "legacy expect with past registration time is rejected");
    /* 容忍窗边界：参考-容忍窗恰好接受，拒绝后合法登记仍可用。 */
    uint64_t tok_edge = degrade_supervisor_claim_expected_node(
        "ghost_recover", 178000 - DEGRADE_TIMEBASE_SKEW_MS);
    CHECK(tok_edge != 0,
          "registration at skew boundary is accepted");
    CHECK(degrade_supervisor_release_expected_node("ghost_recover", tok_edge),
          "boundary token releases");
    uint64_t tok_now =
        degrade_supervisor_claim_expected_node("ghost_recover", 178000);
    CHECK(tok_now != 0, "sane registration after rejection still works");
    CHECK(degrade_supervisor_release_expected_node("ghost_recover", tok_now),
          "sane token releases");
}

static void test_timebase_ratchet_capped_by_wall_clock(void) {
    const int64_t base =
        (int64_t)(clock_now_monotonic_wall_us() / 1000);
    refresh_all_heartbeats(base, NULL);
    degrade_supervisor_tick(base);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "ratchet test starts healthy on the real wall clock");

    /* 架构席棘轮探针：+1000ms 步进 10 次。旧守卫每步都不离谱、
     * 参考被推到 base+10000；新守卫锚墙钟，第 2 步起全部拒绝计数。 */
    const int64_t rejects_before = degrade_timebase_reject_count();
    for (int i = 1; i <= 10; i++)
        degrade_supervisor_tick(base + i * DEGRADE_TIMEBASE_SKEW_MS);
    CHECK(degrade_timebase_reject_count() >= rejects_before + 8,
          "ratchet steps beyond wall clock + skew are rejected and counted");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "rejected ratchet ticks do not degrade");

    /* 参考未被毒化：真实 tick 仍被接受（不被判倒退计数）。 */
    const int64_t rejects_after_ratchet = degrade_timebase_reject_count();
    const int64_t now =
        (int64_t)(clock_now_monotonic_wall_us() / 1000);
    refresh_all_heartbeats(now, NULL);
    degrade_supervisor_tick(now);
    CHECK(degrade_timebase_reject_count() == rejects_after_ratchet,
          "real tick after ratchet attempt is accepted, reference not poisoned");

    /* recover 路径同样锚墙钟：未来步进恢复被拒，真实恢复通。 */
    degrade_set_level_at(DEGRADE_L2, DEGRADE_REASON_COLLISION, now);
    for (int i = 2; i <= 10; i++) {
        CHECK(!degrade_recover_reason(DEGRADE_REASON_COLLISION,
                                      base + i * DEGRADE_TIMEBASE_SKEW_MS),
              "ratchet recovery beyond wall clock + skew is rejected");
    }
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L2,
          "rejected ratchet recoveries leave L2 untouched");
    const int64_t now2 =
        (int64_t)(clock_now_monotonic_wall_us() / 1000);
    CHECK(degrade_recover_reason(DEGRADE_REASON_COLLISION, now2),
          "sane recovery on the real wall clock still works");
}

/* R4：离谱未来心跳钳到守卫参考，不 wedge 新鲜度。旧版钳参考+
 * 容忍窗，存入的未来值让真实心跳随后 1s 内全被判过去忽略、年龄
 * 为负按不新鲜，活节点被误判超时。须在棘轮用例（真实墙钟）后跑。 */
static void test_absurd_heartbeat_clamp_does_not_wedge(void) {
    const int64_t now =
        (int64_t)(clock_now_monotonic_wall_us() / 1000);
    refresh_all_heartbeats(now, NULL);
    degrade_supervisor_tick(now);
    degrade_supervisor_record_heartbeat("control_node", now + 60000);
    degrade_supervisor_record_heartbeat("control_node", now + 10);

    DegradeNodeHealth nodes[DEGRADE_MAX_NODES];
    const int n = degrade_supervisor_node_health(nodes, DEGRADE_MAX_NODES,
                                                 now + 10);
    int64_t control_age = -99999;
    for (int i = 0; i < n; i++) {
        if (strcmp(nodes[i].name, "control_node") == 0)
            control_age = nodes[i].age_ms;
    }
    CHECK(control_age >= 0 && control_age < DEGRADE_HB_TIMEOUT_MS,
          "real heartbeat after an absurd one is accepted, age sane");
}

static void test_health_get_and_empty_all_ok(void) {
    health_init();
    CHECK(!health_is_all_ok(),
          "empty health table is not all-ok (nobody reporting != healthy)");
    CHECK(health_register("health_probe_a", HEALTH_CAP_MONITOR) == 0,
          "register probe a");
    CHECK(health_register("health_probe_b", HEALTH_CAP_CONTROL) == 0,
          "register probe b");
    health_heartbeat("health_probe_a");
    health_heartbeat("health_probe_b");
    HealthSnapshot snap;
    CHECK(health_get("health_probe_b", &snap) == 0,
          "health_get must find non-first registered node");
    CHECK(strcmp(snap.name, "health_probe_b") == 0,
          "health_get returns the requested node");
    CHECK(health_get("health_probe_missing", &snap) == -1,
          "health_get missing node returns -1");
    CHECK(health_is_all_ok(),
          "all fresh heartbeats report all-ok");
}


int main(int argc, char** argv) {
    const char* json_out = NULL;
    if (argc == 3 && strcmp(argv[1], "--json-out") == 0) {
        json_out = argv[2];
    } else if (argc != 1) {
        fprintf(stderr, "usage: %s [--json-out relative/path.json]\n", argv[0]);
        return 2;
    }

    test_health_get_and_empty_all_ok();
    test_missed_heartbeat_degrades();
    test_watchdog_capacity_and_reasons();
    char* evidence_json = test_raw_command_timeout_evidence();
    /* raw-command 用例留下的 L3/HEARTBEAT 由触发方显式恢复，
     * 后续恢复门禁用例从 L0 起步。 */
    refresh_all_heartbeats(3500, NULL);
    CHECK(!degrade_recover_reason(DEGRADE_REASON_HEARTBEAT, 3500),
          "heartbeat L3 must refuse recover_reason");
    CHECK(degrade_recover_stalled(3500),
          "raw-command L3 stall-gate recovery with fresh heartbeats");
    test_dead_node_still_times_out_after_recovery();
    test_collision_not_cleared_by_heartbeat_health();
    test_localization_recovery_gate();
    test_l3_recovery_gate();
    test_healthy_since_not_residual();
    test_timebase_guard_bidirectional();
    test_generic_node_reason();
    test_raw_cmd_watchdog_latch_reset();
    test_projection_snapshot();
    test_sparse_tick_resets_healthy_window();
    test_snapshot_multi_writer_consistent();
    test_stalled_recovery_refuses_stale_table();
    test_sparse_gate_relative_to_declared_period();
    test_low_frequency_observation_density();
    test_observation_distribution_and_declaration_identity();
    test_expected_node_registry();
    test_expected_grace_periodic_tick_and_ownership();
    test_auto_recovery_presence_and_registration_past();
    test_timebase_ratchet_capped_by_wall_clock();  /* 参考进真实墙钟 */
    test_absurd_heartbeat_clamp_does_not_wedge();

    if (evidence_json) {
        printf("SAFETY_EVIDENCE=%s\n", evidence_json);
        if (json_out) {
            FILE* file = fopen(json_out, "w");
            CHECK(file != NULL, "must open requested JSON evidence path");
            if (file) {
                CHECK(fputs(evidence_json, file) >= 0,
                      "must write JSON evidence");
                CHECK(fputc('\n', file) != EOF, "must terminate JSON evidence");
                fclose(file);
            }
        }
        cJSON_free(evidence_json);
    }

    if (g_failures) {
        fprintf(stderr, "test_safety_fault_evidence: %d failure(s)\n", g_failures);
        return 1;
    }
    puts("test_safety_fault_evidence: PASS");
    return 0;
}
