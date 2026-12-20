/* tor_manager_node.c — TOR（接管请求）状态机 + 内嵌 DMS 模型 + MRM 权威（L3-P1）。
 *
 * 职责（单一）：**离散决策**——"系统负责 / 请求接管 / 驾驶员接管 / 最小风险停车"
 * 的状态机。不发连续控制量（铁律：behavior 类节点只决定"做什么"）。MRM 通过
 * `safety/mrm_request` 请求，由 control（纵向减速）与 safety_control（制动下限+双闪）
 * 执行。
 *
 * TOR_TRANSITIONS 是 tools/tor_mrm_sim.py::TOR_TRANSITIONS 的**逐行镜像**（Python 是
 * 仿真单一事实源，`--check-tor-fsm` 已验可达性/无潜伏态）。
 *
 * ODD 退出场景：读 scenario_file 的 `driver` 块（attention/will_takeover/
 * takeover_latency_s）——接管 vs 超时进 MRM 的**唯一差异**在此。
 */
#include "node_plugin.h"
#include "clock_service.h"
#include "transport.h"
#include "discovery.h"
#include "logger.h"
#include "state_machine.h"
#include "topic_registry.h"
#include <cjson/cJSON.h>

#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ── TOR FSM（逐行镜像 tools/tor_mrm_sim.py）──────────────────────── */
enum {
    TOR_ST_OFF = 0, TOR_ST_ACTIVE, TOR_ST_TOR_REQUESTED,
    TOR_ST_DRIVER_TAKEOVER, TOR_ST_MRM,
};
enum {
    TOR_EV_ACTIVATE = 16, TOR_EV_ODD_EXIT, TOR_EV_ODD_REENTER,
    TOR_EV_DRIVER_TAKEOVER, TOR_EV_TOR_TIMEOUT, TOR_EV_SYSTEM_FAULT,
    TOR_EV_MRM_COMPLETE, TOR_EV_RESET,
};

static const TransitionRule TOR_TRANSITIONS[] = {
    { TOR_ST_OFF,             TOR_EV_ACTIVATE,        TOR_ST_ACTIVE,          "OFF + ACTIVATE -> ACTIVE", false },
    { TOR_ST_ACTIVE,          TOR_EV_ODD_EXIT,        TOR_ST_TOR_REQUESTED,   "ACTIVE + ODD_EXIT -> TOR_REQUESTED", false },
    { TOR_ST_ACTIVE,          TOR_EV_SYSTEM_FAULT,    TOR_ST_MRM,             "ACTIVE + SYSTEM_FAULT -> MRM", false },
    { TOR_ST_TOR_REQUESTED,   TOR_EV_DRIVER_TAKEOVER, TOR_ST_DRIVER_TAKEOVER, "TOR_REQUESTED + DRIVER_TAKEOVER -> DRIVER_TAKEOVER", false },
    { TOR_ST_TOR_REQUESTED,   TOR_EV_TOR_TIMEOUT,     TOR_ST_MRM,             "TOR_REQUESTED + TOR_TIMEOUT -> MRM", false },
    { TOR_ST_TOR_REQUESTED,   TOR_EV_ODD_REENTER,     TOR_ST_ACTIVE,          "TOR_REQUESTED + ODD_REENTER -> ACTIVE", false },
    { TOR_ST_TOR_REQUESTED,   TOR_EV_SYSTEM_FAULT,    TOR_ST_MRM,             "TOR_REQUESTED + SYSTEM_FAULT -> MRM", false },
    { TOR_ST_DRIVER_TAKEOVER, TOR_EV_RESET,           TOR_ST_ACTIVE,          "DRIVER_TAKEOVER + RESET -> ACTIVE", false },
    { TOR_ST_MRM,             TOR_EV_MRM_COMPLETE,    TOR_ST_OFF,             "MRM + MRM_COMPLETE -> OFF", false },
    { TOR_ST_MRM,             TOR_EV_RESET,           TOR_ST_ACTIVE,          "MRM + RESET -> ACTIVE", false },
    TRANSITION_TABLE_END,
};

static const char* tor_state_name(int s) {
    switch (s) {
        case TOR_ST_OFF: return "OFF";
        case TOR_ST_ACTIVE: return "ACTIVE";
        case TOR_ST_TOR_REQUESTED: return "TOR_REQUESTED";
        case TOR_ST_DRIVER_TAKEOVER: return "DRIVER_TAKEOVER";
        case TOR_ST_MRM: return "MRM";
        default: return "?";
    }
}

static struct {
    Transport* transport;
    DiscoveryManager* discovery;
    Scheduler* scheduler;
    double frequency_hz;

    ReflectiveStateMachine sm;

    /* 参数 */
    double tor_countdown_s;
    double tor_odd_exit_dwell_s;
    double tor_odd_reenter_dwell_s;
    double mrm_settle_s;
    double startup_grace_s;
    double mrm_decel_mps2;   /* 仅上报给消费方/调试 */
    char   scenario_file[512];

    /* DMS 内嵌模型 */
    int    dms_attention;
    int    dms_will_takeover;
    double dms_takeover_latency_s;

    /* 输入快照 */
    volatile int has_odd;
    int    odd_in;
    char   odd_reason[32];
    double sim_t_us;               /* 场景相对微秒（首帧 vehicle/state 锚定后）*/
    double sim_anchor_us;          /* 首帧 vehicle/state.t_us（单调绝对值）*/
    int    has_sim_anchor;
    volatile int has_vehicle;
    double speed;
    volatile int has_system_fault;   /* degrade>=L3 才算 TOR 系统故障（见下）*/
    volatile int degrade_level;      /* safety/evidence 最新 degrade 等级 */

    /* 运行时 */
    double sim_t_s;            /* 上次处理的仿真时刻 */
    double out_dwell_s;
    double in_dwell_s;
    double t_tor_entry_s;
    double t_mrm_entry_s;
    double mrm_stop_hold_s;
    double since_start_s;
    int    activated;
    int    mrm_from_fault;  /* MRM 入口：1=SYSTEM_FAULT 0=TOR 超时（恢复条件不同）*/

    TaskBase taskbase;         /* 托管模式 */
} g;

/* ───────────────────────── 场景 driver 块 ───────────────────────── */
static void load_scenario_driver(const char* path) {
    if (!path || !path[0]) return;
    FILE* f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > (16 * 1024 * 1024)) { fclose(f); return; }
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    buf[rd] = '\0';
    fclose(f);
    cJSON* root = cJSON_Parse(buf);
    free(buf);
    if (!root) return;
    cJSON* drv = cJSON_GetObjectItemCaseSensitive(root, "driver");
    if (cJSON_IsObject(drv)) {
        cJSON* j;
        if ((j = cJSON_GetObjectItemCaseSensitive(drv, "attention")) && cJSON_IsBool(j))
            g.dms_attention = cJSON_IsTrue(j) ? 1 : 0;
        if ((j = cJSON_GetObjectItemCaseSensitive(drv, "will_takeover")) && cJSON_IsBool(j))
            g.dms_will_takeover = cJSON_IsTrue(j) ? 1 : 0;
        if ((j = cJSON_GetObjectItemCaseSensitive(drv, "takeover_latency_s")) && cJSON_IsNumber(j))
            g.dms_takeover_latency_s = j->valuedouble;
    }
    cJSON_Delete(root);
}

/* ───────────────────────── 订阅回调 ───────────────────────── */
static void on_odd_state(const Message* msg, void* ud) {
    (void)ud;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* in = cJSON_GetObjectItemCaseSensitive(root, "in_odd");
    cJSON* vs = cJSON_GetObjectItemCaseSensitive(root, "violations");
    /* ODD 退出与 degrade ladder 不双重记账：violations 只剩 "degraded"
     * （degrade>0）时，故障已由 degrade ladder 按等级处置（L1 限速禁变道/
     * L2 MRM 停车/L3 立即停，各有恢复路径），TOR 再发接管请求只会把
     * 可恢复降级放大成接管释放（刹车放开）或 MRM->OFF 永久锁存
     * （r157_hard_brake collision L2、park localization L2 实测）。
     * TOR 只对外部 ODD 条件（能见度/定位/路由等非 degraded 违规）发
     * TOR；degrade 本身只在 L3 时经 SYSTEM_FAULT 进 MRM（见
     * on_safety_evidence）。violations 缺失时回退 in_odd 原值。 */
    if (cJSON_IsArray(vs)) {
        int external_viol = 0;
        g.odd_reason[0] = '\0';
        for (int i = 0; i < cJSON_GetArraySize(vs); i++) {
            cJSON* v = cJSON_GetArrayItem(vs, i);
            if (!cJSON_IsString(v)) continue;
            if (strcmp(v->valuestring, "degraded") == 0) continue;
            external_viol = 1;
            if (!g.odd_reason[0])
                snprintf(g.odd_reason, sizeof(g.odd_reason), "%s", v->valuestring);
        }
        g.odd_in = external_viol ? 0 : 1;
        g.has_odd = 1;
    } else if (cJSON_IsBool(in)) {
        g.odd_in = cJSON_IsTrue(in) ? 1 : 0; g.has_odd = 1;
        g.odd_reason[0] = '\0';
    }
    /* 时钟单源：odd/state.t_s 不再驱动本节点时钟。odd 与 tor 各自以
     * 首帧 vehicle/state 为锚，锚点差（订阅/回调时序）混进同一 sim_t_us
     * 会让 dt 与 TOR 入口时刻跳变；且 odd 修复前 t_s 是单调绝对秒、
     * 修复后是相对秒，与 vehicle/state.t_us（绝对微秒）混写同一字段
     * 在任一口径下都不成立。时钟只认 vehicle/state（见 on_vehicle_state）。 */
    cJSON_Delete(root);
}

static void on_vehicle_state(const Message* msg, void* ud) {
    (void)ud;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* j = cJSON_GetObjectItemCaseSensitive(root, "t_us");
    if (cJSON_IsNumber(j)) {
        /* t_us 是单调钟绝对值（soft-rt 下恒 >> 场景时长）：以首帧为锚
         * 转场景相对微秒。本节点此前只用差分（dt/倒计时）故未爆，但
         * 发布的 t_s 是绝对秒、且与 odd 的相对 t_s 混源（见 on_odd_state）。
         * 时钟回跳 >1s（场景重启）重锚为新纪元。 */
        double raw_us = j->valuedouble;
        if (!g.has_sim_anchor || raw_us < g.sim_anchor_us - 1e6) {
            g.sim_anchor_us = raw_us;
            g.has_sim_anchor = 1;
            g.sim_t_s = 0.0;
        }
        g.sim_t_us = raw_us - g.sim_anchor_us;
        if (g.sim_t_us < 0.0) g.sim_t_us = 0.0;
    }
    /* flowsim 的 vehicle/state 车速字段是 "spd"（见 flowsim_node.cpp 的 vstate 发布），
     * 全仓其余消费者（control/planning/perception/behavior/monitor）都读 "spd"。
     * 这里原写 "speed" → g.speed 恒为 0 → MRM 的停稳判据 |speed|<0.1 立刻就真，
     * MRM 在车还在 20 m/s 时就宣告 MRM_COMPLETE 并退回 OFF（L3 门禁实测捕获）。
     * 保留 "speed" 作为兼容回退，但以 "spd" 为准。 */
    j = cJSON_GetObjectItemCaseSensitive(root, "spd");
    if (!cJSON_IsNumber(j)) j = cJSON_GetObjectItemCaseSensitive(root, "speed");
    if (cJSON_IsNumber(j)) { g.speed = j->valuedouble; g.has_vehicle = 1; }
    cJSON_Delete(root);
}

static void on_safety_evidence(const Message* msg, void* ud) {
    (void)ud;
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* deg = cJSON_GetObjectItemCaseSensitive(root, "degrade");
    if (cJSON_IsObject(deg)) {
        cJSON* lv = cJSON_GetObjectItemCaseSensitive(deg, "level");
        if (cJSON_IsNumber(lv)) {
            /* 只有 L3（立即停：心跳失联/raw_cmd 超时）才是 TOR 的
             * SYSTEM_FAULT。L1/L2 是 degrade ladder 的可恢复降级
             * （L1 限速、L2 MRM 停车后停稳/触发方恢复），旧口径
             * degrade>0 即进 TOR MRM->OFF 全刹锁存且无 RESET 出口，
             * 把 ladder 的恢复路径全部堵死：collision L2 停稳本可
             * 清除续行、localization L2 定位恢复本可续行，都变成
             * 永久趴窝。L2 的停车动作由 ladder 消费方（control/
             * safety mrm_stop）执行，不需要 TOR 再锁一层。 */
            g.degrade_level = lv->valueint;
            g.has_system_fault = (lv->valueint >= 3) ? 1 : 0;
        }
    }
    cJSON_Delete(root);
}

/* ───────────────────────── 发布 ───────────────────────── */
static void publish_mrm(void) {
    int st = statem_current(&g.sm);
    int active = (st == TOR_ST_MRM);
    /* 自动化停驶信号（control/safety 双消费，唯一权威在此）：
     * DRIVER_TAKEOVER → 自动化释放；MRM → 制动下限；
     * MRM 完成 OFF（activated 后）→ 全刹锁存不自动起步，
     * 直到 RESET 回 ACTIVE。旧实现只发 active，接管/OFF 后
     * control 照常自动驾驶。启动前 OFF（未 activated）不锁存。 */
    int takeover = (st == TOR_ST_DRIVER_TAKEOVER);
    int automation_stop = takeover || active ||
                          (st == TOR_ST_OFF && g.activated);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "active", active);
    cJSON_AddBoolToObject(root, "automation_stop", automation_stop);
    cJSON_AddBoolToObject(root, "takeover", takeover);
    cJSON_AddStringToObject(root, "state", tor_state_name(st));
    cJSON_AddNumberToObject(root, "target_speed", 0.0);
    cJSON_AddBoolToObject(root, "hold", automation_stop);
    cJSON_AddStringToObject(root, "reason", active ? (g.odd_reason[0] ? g.odd_reason : "system_fault") : "");
    char* s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (s) { transport_publish(g.transport, TOPIC_SAFETY_MRM, (const uint8_t*)s, (uint32_t)strlen(s) + 1); free(s); }
}

static void publish_tor(void) {
    int st = statem_current(&g.sm);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "state", tor_state_name(st));
    double cd = 0.0;
    if (st == TOR_ST_TOR_REQUESTED) cd = g.tor_countdown_s - (g.sim_t_s - g.t_tor_entry_s);
    cJSON_AddNumberToObject(root, "countdown_s", cd > 0.0 ? cd : 0.0);
    cJSON_AddBoolToObject(root, "odd_in", g.odd_in);
    cJSON_AddStringToObject(root, "reason", g.odd_reason[0] ? g.odd_reason : (st == TOR_ST_ACTIVE ? "" : "odd"));
    cJSON* dms = cJSON_AddObjectToObject(root, "dms");
    cJSON_AddBoolToObject(dms, "attention", g.dms_attention);
    cJSON_AddBoolToObject(dms, "will_takeover", g.dms_will_takeover);
    cJSON_AddNumberToObject(dms, "takeover_latency_s", g.dms_takeover_latency_s);
    cJSON* mrm = cJSON_AddObjectToObject(root, "mrm");
    cJSON_AddBoolToObject(mrm, "active", st == TOR_ST_MRM);
    cJSON_AddNumberToObject(mrm, "target_speed", 0.0);
    cJSON_AddNumberToObject(root, "speed", g.speed);
    cJSON_AddNumberToObject(root, "t_s", g.sim_t_s);
    char* s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (s) { transport_publish(g.transport, TOPIC_TOR_STATE, (const uint8_t*)s, (uint32_t)strlen(s) + 1); free(s); }
}

static void send_ev(int ev) { (void)statem_send_event(&g.sm, ev, NULL); }

/* ───────────────────────── 执行 ───────────────────────── */
static void tor_manager_tick(void) {
    double t_s = g.sim_t_us / 1e6;
    double dt = (g.sim_t_s > 0.0) ? (t_s - g.sim_t_s) : 0.05;
    if (dt <= 0.0 || dt > 1.0) dt = 0.05;
    g.sim_t_s = t_s;
    g.since_start_s += dt;

    /* 去抖累计 */
    if (g.has_odd && !g.odd_in) g.out_dwell_s += dt; else g.out_dwell_s = 0.0;
    if (g.has_odd && g.odd_in)  g.in_dwell_s += dt;  else g.in_dwell_s = 0.0;

    int st = statem_current(&g.sm);

    /* 启动宽限后激活一次 */
    if (st == TOR_ST_OFF && !g.activated && g.since_start_s >= g.startup_grace_s) {
        send_ev(TOR_EV_ACTIVATE); g.activated = 1;
    } else if (st == TOR_ST_OFF && g.activated &&
               !g.has_system_fault && g.degrade_level == 0 &&
               g.in_dwell_s >= g.tor_odd_reenter_dwell_s &&
               fabs(g.speed) < 0.1) {
        /* MRM 完成 OFF 的恢复出口（旧口径无出口：OFF 全刹锁存永久，
         * 故障/ODD 早已恢复也永不续行）。条件消失才重激活：无系统
         * 故障、degrade 已回 L0、外部 ODD 条件持续恢复达去抖时长、
         * 车辆停稳。四者缺一保持 OFF 锁存，不弱化停驶语义。 */
        send_ev(TOR_EV_ACTIVATE);
        g.mrm_from_fault = 0;
    }
    st = statem_current(&g.sm);

    if (st == TOR_ST_ACTIVE) {
        if (g.has_system_fault) { send_ev(TOR_EV_SYSTEM_FAULT); g.mrm_from_fault = 1; }
        else if (g.out_dwell_s >= g.tor_odd_exit_dwell_s) {
            send_ev(TOR_EV_ODD_EXIT); g.t_tor_entry_s = t_s;
        }
    } else if (st == TOR_ST_TOR_REQUESTED) {
        if (g.has_system_fault) {
            send_ev(TOR_EV_SYSTEM_FAULT); g.mrm_from_fault = 1;
        } else if (g.in_dwell_s >= g.tor_odd_reenter_dwell_s) {
            send_ev(TOR_EV_ODD_REENTER);
        } else {
            double in_tor = t_s - g.t_tor_entry_s;
            int takeover = g.dms_will_takeover && g.dms_attention && (in_tor >= g.dms_takeover_latency_s);
            if (takeover) send_ev(TOR_EV_DRIVER_TAKEOVER);
            else if (in_tor >= g.tor_countdown_s) {
                send_ev(TOR_EV_TOR_TIMEOUT); g.mrm_from_fault = 0;
            }
        }
    } else if (st == TOR_ST_MRM) {
        if (g.t_mrm_entry_s <= 0.0) { g.t_mrm_entry_s = t_s; g.mrm_stop_hold_s = 0.0; }
        if (fabs(g.speed) < 0.1) g.mrm_stop_hold_s += dt; else g.mrm_stop_hold_s = 0.0;
        /* MRM 恢复出口（FSM 的 MRM+RESET 此前无人发送）：触发条件
         * 消失才回 ACTIVE——故障型 MRM 须 degrade 回 L0 且外部 ODD
         * 条件恢复；超时型 MRM（驾驶员未接管）须外部 ODD 条件持续
         * 恢复达去抖时长。ODD 仍退出/故障仍在时照常走 MRM_COMPLETE
         * 进 OFF 锁存，停驶语义不弱化。 */
        int cond_cleared = g.mrm_from_fault
            ? (!g.has_system_fault && g.degrade_level == 0 &&
               g.in_dwell_s >= g.tor_odd_reenter_dwell_s)
            : (g.in_dwell_s >= g.tor_odd_reenter_dwell_s &&
               !g.has_system_fault);
        if (cond_cleared) {
            send_ev(TOR_EV_RESET);
            g.t_mrm_entry_s = 0.0; g.mrm_stop_hold_s = 0.0;
            g.mrm_from_fault = 0;
        } else if (g.mrm_stop_hold_s >= g.mrm_settle_s) {
            send_ev(TOR_EV_MRM_COMPLETE); g.t_mrm_entry_s = 0.0;
        }
    } else if (st == TOR_ST_DRIVER_TAKEOVER) {
        /* 驾驶员接管后，ODD 恢复即可复位（简化：接管即视为已退出 TOR）*/
        if (g.in_dwell_s >= g.tor_odd_reenter_dwell_s) send_ev(TOR_EV_RESET);
    }

    publish_mrm();
    publish_tor();
}

static int tor_manager_execute(TaskBase* task) {
    pthread_setname_np(pthread_self(), "tor_manager");
    long period_us = (g.frequency_hz > 0.0) ? (long)(1000000.0 / g.frequency_hz) : 50000L;
    while (!task->should_stop) {
        usleep((unsigned long)period_us);
        if (task->should_stop) break;
        tor_manager_tick();
    }
    return 0;
}

static const TaskInterface tor_manager_vtable = { .execute = tor_manager_execute };

/* ───────────────────────── NodePlugin lifecycle ───────────────────────── */
static const char* s_inputs[] = {
    TOPIC_ODD_STATE, TOPIC_VEHICLE_STATE, "safety/evidence", NULL,
};
static const char* s_outputs[] = { TOPIC_TOR_STATE, TOPIC_SAFETY_MRM, NULL };

static NodePlugin s_plugin;

static int tor_manager_init(MessageBus* bus, Transport* transport,
                            DiscoveryManager* discovery, Scheduler* scheduler,
                            const char* params_json) {
    (void)bus;
    memset(&g, 0, sizeof(g));
    g.transport = transport;
    g.discovery = discovery;
    g.scheduler = scheduler;
    g.frequency_hz = 20.0;
    g.tor_countdown_s = 10.0;
    g.tor_odd_exit_dwell_s = 0.5;
    g.tor_odd_reenter_dwell_s = 1.0;
    /* settle 1.5s（原 1.0）：评估器 0.25s 采样下，1.0s 停稳的
     * 首个停稳样本到 OFF 样本跨度最坏只有 0.75s，采样相位差
     * 一点就跌破 0.75s 证明线（CI 50601464159 实测 3 帧/
     * 0.74997s）。1.5s 给采样量化留 0.5s 裕量，MRM 完成宣告
     * 更保守，停驶语义不弱化。 */
    g.mrm_settle_s = 1.5;
    g.startup_grace_s = 2.0;
    g.mrm_decel_mps2 = 1.5;
    g.dms_attention = 1;
    g.dms_will_takeover = 1;
    g.dms_takeover_latency_s = 1.5;

    if (params_json) {
        cJSON* p = cJSON_Parse(params_json);
        if (p) {
            cJSON* j;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "frequency_hz")) && cJSON_IsNumber(j))
                g.frequency_hz = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "tor_countdown_s")) && cJSON_IsNumber(j))
                g.tor_countdown_s = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "tor_odd_exit_dwell_s")) && cJSON_IsNumber(j))
                g.tor_odd_exit_dwell_s = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "tor_odd_reenter_dwell_s")) && cJSON_IsNumber(j))
                g.tor_odd_reenter_dwell_s = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "mrm_settle_s")) && cJSON_IsNumber(j))
                g.mrm_settle_s = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "startup_grace_s")) && cJSON_IsNumber(j))
                g.startup_grace_s = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "mrm_decel_mps2")) && cJSON_IsNumber(j))
                g.mrm_decel_mps2 = j->valuedouble;
            if ((j = cJSON_GetObjectItemCaseSensitive(p, "scenario_file")) && cJSON_IsString(j))
                snprintf(g.scenario_file, sizeof(g.scenario_file), "%s", j->valuestring);
            cJSON_Delete(p);
        }
    }
    load_scenario_driver(g.scenario_file);

    statem_init(&g.sm, TOR_TRANSITIONS, TOR_ST_OFF, "tor_manager");

    transport_subscribe(transport, TOPIC_ODD_STATE, on_odd_state, NULL);
    transport_subscribe(transport, TOPIC_VEHICLE_STATE, on_vehicle_state, NULL);
    transport_subscribe(transport, "safety/evidence", on_safety_evidence, NULL);

    transport_advertise(transport, TOPIC_TOR_STATE, 0u);
    transport_advertise(transport, TOPIC_SAFETY_MRM, 0u);
    discovery_advertise(discovery, TOPIC_TOR_STATE, 0u, CAP_PUBLISHER, g.frequency_hz);
    discovery_advertise(discovery, TOPIC_SAFETY_MRM, 0u, CAP_PUBLISHER, g.frequency_hz);

    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "tor_manager");
    cfg.priority         = TASK_PRIORITY_HIGH;
    cfg.max_frequency_hz = g.frequency_hz;
    cfg.enable_stats     = true;
    if (task_base_init(&g.taskbase, &tor_manager_vtable, &cfg) != 0) {
        LOG_WARN("tor_manager", "task_base_init failed");
        return -1;
    }
    LOG_INFO("tor_manager", "initialized (%.1f Hz, countdown=%.0fs, will_takeover=%d, latency=%.1fs)",
             g.frequency_hz, g.tor_countdown_s, g.dms_will_takeover, g.dms_takeover_latency_s);
    return 0;
}

static int tor_manager_start(void) {
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) { LOG_WARN("tor_manager", "node_start_managed failed: %d", rc); return rc; }
    LOG_INFO("tor_manager", "started (managed)");
    node_announce_self(g.transport, &s_plugin);
    return 0;
}

static void tor_manager_stop(void) { task_stop(&g.taskbase); }
static void tor_manager_cleanup(void) { task_stop(&g.taskbase); task_base_destroy(&g.taskbase); }
static int tor_manager_health(void) { return g.has_odd ? 0 : 1; }

static NodePlugin s_plugin = {
    .api_version   = NODE_PLUGIN_API_VERSION,
    .name          = "tor_manager",
    .version       = "1.0.0",
    .description   = "TOR state machine + DMS model + MRM authority (L3-P1)",
    .input_topics  = s_inputs,
    .output_topics = s_outputs,
    .init          = tor_manager_init,
    .start         = tor_manager_start,
    .stop          = tor_manager_stop,
    .cleanup       = tor_manager_cleanup,
    .health        = tor_manager_health,
    .taskbase      = &g.taskbase,
};

NodePlugin* node_get_plugin(void) { return &s_plugin; }
