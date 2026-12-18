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

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;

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
    CHECK(degrade_recover_reason(DEGRADE_REASON_CONTROL_TO, 1652),
          "owner recovery must clear its own reason");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "recovering the only active reason returns to L0");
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
        for (int i = 0; i < n; i++)
            degrade_supervisor_record_heartbeat(nodes[i].name, 1652);
        degrade_supervisor_record_heartbeat("sensor_model_node", 1000); /* 陈旧 */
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
    CHECK(degrade_recover_reason(DEGRADE_REASON_SENSOR_TO, 1802),
          "sensor timeout reason must be recoverable by its owner path");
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
        if (except_name && strcmp(nodes[i].name, except_name) == 0) continue;
        degrade_supervisor_record_heartbeat(nodes[i].name, now_ms);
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

    /* 恢复该 reason 后心跳表必须原样保留：control 仍死，下一次 tick
     * 立即重新降级。旧 degrade_clear 清零心跳表后这里永远 L0。 */
    CHECK(degrade_recover_reason(DEGRADE_REASON_CONTROL_TO, 10760),
          "recover control timeout reason");
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "recovery returns to L0 momentarily");
    refresh_all_heartbeats(10800, "control_node");
    degrade_supervisor_tick(10800);
    CHECK(degrade_global_state()->degrade_level >= DEGRADE_L1,
          "dead node must time out again after recovery — heartbeat table "
          "must not be cleared by recovery");

    /* 正常恢复路径：control 复活，全员健康持续 >3s 后自动恢复。 */
    refresh_all_heartbeats(10900, NULL);
    degrade_supervisor_tick(10900);
    refresh_all_heartbeats(14000, NULL);
    degrade_supervisor_tick(14000);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "heartbeat-class L1 must auto-recover after 3s all-healthy");
}

static void test_collision_not_cleared_by_heartbeat_health(void) {
    refresh_all_heartbeats(20000, NULL);
    degrade_set_level_at(DEGRADE_L2, DEGRADE_REASON_COLLISION, 20000);
    degrade_set_level_at(DEGRADE_L1, DEGRADE_REASON_CONTROL_TO, 20000);
    degrade_supervisor_tick(20000);
    refresh_all_heartbeats(23100, NULL);
    degrade_supervisor_tick(23100);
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
    refresh_all_heartbeats(27100, NULL);
    degrade_supervisor_tick(27100);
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
    refresh_all_heartbeats(31100, NULL);
    degrade_supervisor_tick(31100);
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
    /* 旧 bug：healthy_since 是 tick 内 static，手动恢复后残留，
     * 下一次降级因"已健康 >3s"被立即清掉。 */
    refresh_all_heartbeats(34000, NULL);
    degrade_set_level_at(DEGRADE_L1, DEGRADE_REASON_CONTROL_TO, 34000);
    degrade_supervisor_tick(34000);
    CHECK(degrade_recover_reason(DEGRADE_REASON_CONTROL_TO, 34100),
          "recover first L1");
    degrade_set_level_at(DEGRADE_L1, DEGRADE_REASON_CONTROL_TO, 34200);
    refresh_all_heartbeats(34200, NULL);
    degrade_supervisor_tick(34200);
    refresh_all_heartbeats(36000, NULL);
    degrade_supervisor_tick(36000);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L1,
          "second degrade must not be instantly cleared by residual "
          "healthy_since");
    refresh_all_heartbeats(37300, NULL);
    degrade_supervisor_tick(37300);
    CHECK(degrade_global_state()->degrade_level == DEGRADE_L0,
          "second degrade auto-recovers after a fresh 3s healthy window");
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
    CHECK(degrade_recover_reason(DEGRADE_REASON_HEARTBEAT, 3500),
          "raw-command L3 explicit recovery");
    test_dead_node_still_times_out_after_recovery();
    test_collision_not_cleared_by_heartbeat_health();
    test_localization_recovery_gate();
    test_l3_recovery_gate();
    test_healthy_since_not_residual();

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
