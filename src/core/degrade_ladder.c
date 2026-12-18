/**
 * degrade_ladder.c — 降级阶梯完整实现
 *
 * 三层消费（§11.2）：
 *   1. Supervisor — 监控节点心跳超时，自动递进等级
 *   2. 各层策略 — degrade_layer_action() 输出该层动作
 *   3. 原因码 + 时间戳 — 谁触发的、为什么、何时
 *
 * 时间单位均为毫秒。
 */

#include "degrade_ladder.h"
#include "clock_service.h"
#include "logger.h"
#include <string.h>
#include <stdio.h>
#if defined(_WIN32)
#include <pthread.h>
#endif

/* ── 原子读写(跨编译器) ─────────────────────────────────────────────────
 * GCC 与 Clang 对 C11 <stdatomic.h> 的 atomic_load/atomic_store 处理不同:
 * GCC 展开为通用 __atomic_load/__atomic_store 内建,接受普通 volatile 标量;
 * Clang 展开为 __c11_atomic_* 内建,严格要求操作数是 _Atomic 限定类型,否则
 * 直接编译报错。本模块的共享状态字段是 volatile(且 degrade_ladder.h 被 extern
 * "C" 的 C++ TU 复用,无法把字段改成 C 专属的 _Atomic 关键字)。
 *
 * 故统一改用两编译器共有的 __atomic_* 内建(通用形式,支持含 double 在内的
 * 任意标量、且接受非 _Atomic 的 volatile 指针)。这正是 GCC stdatomic 宏在
 * Linux 上原本展开成的东西,codegen 与原路径一致,Linux 行为零变化。
 * __typeof__ 与语句表达式 ({...}) 为 GCC/Clang 共有扩展。 */
/* 临时量类型用 `*(ptr) + 0`:算术提升会去掉 volatile 限定,得到纯值类型,
 * 避免把 volatile 指针传给 __atomic_* 的非 volatile 输出/输入形参而告警。 */
#if defined(_WIN32)
static pthread_mutex_t g_degrade_atomic_mutex = PTHREAD_MUTEX_INITIALIZER;
#define FLOW_ATOMIC_STORE(ptr, val)                                       \
    do { pthread_mutex_lock(&g_degrade_atomic_mutex);                     \
         *(ptr) = (val);                                                  \
         pthread_mutex_unlock(&g_degrade_atomic_mutex); } while (0)
#define FLOW_ATOMIC_LOAD(ptr) (*(ptr))
#else
#define FLOW_ATOMIC_STORE(ptr, val)                                       \
    do { __typeof__(*(ptr) + 0) _v = (val);                               \
         __atomic_store((ptr), &_v, __ATOMIC_SEQ_CST); } while (0)
#define FLOW_ATOMIC_LOAD(ptr)                                             \
    ({ __typeof__(*(ptr) + 0) _r;                                         \
       __atomic_load((ptr), &_r, __ATOMIC_SEQ_CST); _r; })
#endif

/* ══════════════════════════════════════════════════════════ */
/*  全局状态                                                     */
/* ══════════════════════════════════════════════════════════ */

static DegradeState g_degrade = {
    .degrade_level          = 0,
    .degrade_reason         = 0,
    .degrade_timestamp_ms   = 0,
    .l1_disable_lane_change = 0,
    .l1_speed_limit         = 0.0,
    .l1_safety_margin       = 1.0,
};

/* ══════════════════════════════════════════════════════════ */
/*  Supervisor 内部状态                                          */
/* ══════════════════════════════════════════════════════════ */

typedef struct {
    char    name[DEGRADE_NODE_NAME_LEN];
    int64_t last_heartbeat_ms;  /* 上次心跳 (monotonic 墙钟 ms) */
    int64_t timeout_since_ms;
    bool    seen;               /* 是否收到过心跳（与 last==0 区分：t=0 也是合法心跳） */
} DegradeNodeEntry;

static struct {
    DegradeNodeEntry nodes[DEGRADE_MAX_NODES];
    int              node_count;
} g_supervisor;

/* 按来源记账：每个 reason 独立记录其当前等级与触发时刻。
 * 当前等级/原因/时间戳是这张表的投影（recompute 写入 g_degrade），
 * 不是事实源本身——恢复某个 reason 只动它自己那一行。 */
static int     g_reason_level[DEGRADE_REASON_MAX + 1];
static int64_t g_reason_since_ms[DEGRADE_REASON_MAX + 1];

/* 自动恢复去抖：全员心跳健康自何时起。文件级状态，任何升级/恢复/
 * 不健康 tick 都重置——旧实现是 tick 内 static，手动 clear 后残留旧值
 * 会让下一次降级被"已健康 >3s"立即清掉（审计 D5）。 */
static int64_t g_healthy_since_ms;
static bool    g_healthy_tracking;

/* tick 时基守卫：见过最大的 now_ms。倒退的 tick 直接忽略，防时基误接
 * （仿真重置/时钟源混用）把全员年龄 clamp 成 0 判健康。 */
static int64_t g_last_tick_ms;
static bool    g_tick_seen;

/* ══════════════════════════════════════════════════════════ */
/*  全局状态 API                                                  */
/* ══════════════════════════════════════════════════════════ */

DegradeState* degrade_global_state(void) {
    return &g_degrade;
}

bool degrade_reason_is_heartbeat_class(int reason) {
    switch (reason) {
        case DEGRADE_REASON_PLANNING_TO:
        case DEGRADE_REASON_CONTROL_TO:
        case DEGRADE_REASON_FUSION_TO:
        case DEGRADE_REASON_SENSOR_TO:
        case DEGRADE_REASON_HEARTBEAT:
            return true;
        default:
            return false;
    }
}

/* 把记账表投影到 g_degrade：等级取最高活跃 reason；同级时非心跳类
 * 优先（更需要人看），再同级取最近触发。参数按等级确定性赋值，
 * 不留上一等级的残留值。 */
static void recompute_projection(void) {
    int best_level = DEGRADE_L0;
    int best_reason = DEGRADE_REASON_NONE;
    int64_t best_since = 0;
    for (int r = 1; r <= DEGRADE_REASON_MAX; r++) {
        int lv = g_reason_level[r];
        if (lv <= DEGRADE_L0) continue;
        bool better = false;
        if (lv > best_level) better = true;
        else if (lv == best_level && best_reason != DEGRADE_REASON_NONE) {
            bool r_hb = degrade_reason_is_heartbeat_class(r);
            bool best_hb = degrade_reason_is_heartbeat_class(best_reason);
            if (best_hb && !r_hb) better = true;
            else if (r_hb == best_hb && g_reason_since_ms[r] > best_since)
                better = true;
        }
        if (better) {
            best_level = lv;
            best_reason = r;
            best_since = g_reason_since_ms[r];
        }
    }

    FLOW_ATOMIC_STORE(&g_degrade.degrade_level, best_level);
    FLOW_ATOMIC_STORE(&g_degrade.degrade_reason, best_reason);
    FLOW_ATOMIC_STORE(&g_degrade.degrade_timestamp_ms,
                      best_level > DEGRADE_L0 ? best_since : 0);
    FLOW_ATOMIC_STORE(&g_degrade.l1_disable_lane_change,
                      best_level >= DEGRADE_L1 ? 1 : 0);
    FLOW_ATOMIC_STORE(&g_degrade.l1_speed_limit,
                      best_level >= DEGRADE_L3 ? 0.0 :
                      best_level >= DEGRADE_L2 ? 3.0 : 0.0);
    FLOW_ATOMIC_STORE(&g_degrade.l1_safety_margin,
                      best_level >= DEGRADE_L3 ? 3.0 :
                      best_level >= DEGRADE_L2 ? 2.0 :
                      best_level >= DEGRADE_L1 ? 1.5 : 1.0);
}

void degrade_set_level_at(int level, int reason, int64_t now_ms) {
    if (level <= DEGRADE_L0 || level > DEGRADE_L3) return;
    if (reason <= DEGRADE_REASON_NONE || reason > DEGRADE_REASON_MAX) return;

    /* 同一来源只升不降；重复同级触发不刷新触发时刻（证据时间不漂移）。 */
    if (level <= g_reason_level[reason]) return;
    g_reason_level[reason] = level;
    g_reason_since_ms[reason] = now_ms;
    g_healthy_tracking = false;
    recompute_projection();
}

void degrade_set_level(int level, int reason) {
    degrade_set_level_at(level, reason,
                         (int64_t)(clock_now_monotonic_wall_us() / 1000));
}

bool degrade_recover_reason(int reason, int64_t now_ms) {
    (void)now_ms;
    if (reason <= DEGRADE_REASON_NONE || reason > DEGRADE_REASON_MAX)
        return false;
    if (g_reason_level[reason] <= DEGRADE_L0) return false;
    g_reason_level[reason] = DEGRADE_L0;
    g_reason_since_ms[reason] = 0;
    g_healthy_tracking = false;
    recompute_projection();
    return true;
}

/* 全部已注册节点心跳是否新鲜（年龄 <= 超时阈值）。从未心跳的条目
 * 不存在（条目在首个心跳时创建），seen=false 只可能是内部不一致，
 * 按不新鲜处理。 */
static bool all_heartbeats_fresh(int64_t now_ms) {
    for (int i = 0; i < g_supervisor.node_count; i++) {
        const DegradeNodeEntry* e = &g_supervisor.nodes[i];
        if (!e->seen) return false;
        if (now_ms - e->last_heartbeat_ms > DEGRADE_HB_TIMEOUT_MS)
            return false;
    }
    return true;
}

bool degrade_recover_stalled(int64_t now_ms) {
    bool any_active = false;
    for (int r = 1; r <= DEGRADE_REASON_MAX; r++) {
        if (g_reason_level[r] <= DEGRADE_L0) continue;
        any_active = true;
        if (r == DEGRADE_REASON_COLLISION) continue;  /* MRM 完成可清 */
        if (degrade_reason_is_heartbeat_class(r)) continue;  /* 下面统一查新鲜度 */
        /* localization / manual / large_cte：停稳不证明条件消失。 */
        return false;
    }
    if (!any_active) return false;
    /* 心跳类记账在场时，死节点挡住停稳恢复——停稳不清死节点。 */
    for (int r = 1; r <= DEGRADE_REASON_MAX; r++) {
        if (g_reason_level[r] > DEGRADE_L0 &&
            degrade_reason_is_heartbeat_class(r) &&
            !all_heartbeats_fresh(now_ms))
            return false;
    }
    for (int r = 1; r <= DEGRADE_REASON_MAX; r++) {
        g_reason_level[r] = DEGRADE_L0;
        g_reason_since_ms[r] = 0;
    }
    g_healthy_tracking = false;
    recompute_projection();
    return true;
}

/* ══════════════════════════════════════════════════════════ */
/*  各层消费 API                                                  */
/* ══════════════════════════════════════════════════════════ */

DegradeAction degrade_layer_action(void) {
    int level  = (int)FLOW_ATOMIC_LOAD(&g_degrade.degrade_level);
    int reason = (int)FLOW_ATOMIC_LOAD(&g_degrade.degrade_reason);
    double speed_limit = (double)FLOW_ATOMIC_LOAD(&g_degrade.l1_speed_limit);
    double safety_margin = (double)FLOW_ATOMIC_LOAD(&g_degrade.l1_safety_margin);
    int disable_lc = (int)FLOW_ATOMIC_LOAD(&g_degrade.l1_disable_lane_change);

    DegradeAction act;
    memset(&act, 0, sizeof(act));
    act.degrade_level  = level;
    act.degrade_reason = reason;
    act.safety_margin  = (safety_margin > 0.1) ? safety_margin : 1.0;

    switch (level) {
    case DEGRADE_L0:
        /* 全功能——无限制 */
        break;

    case DEGRADE_L1:
        /* 降级：禁变道、限速、加大安全余量 */
        act.disable_lane_change = (disable_lc != 0);
        act.speed_limit = speed_limit;
        act.safety_margin = (safety_margin > 1.0) ? safety_margin : 1.5;
        break;

    case DEGRADE_L2:
        /* MRM：车道内减速停车 */
        act.disable_lane_change = true;
        act.mrm_stop = true;
        act.speed_limit = (speed_limit > 0.0) ? speed_limit : 3.0;
        act.safety_margin = 2.0;
        break;

    case DEGRADE_L3:
        /* 立即停 */
        act.disable_lane_change = true;
        act.immediate_stop = true;
        act.mrm_stop = true;
        act.speed_limit = 0.0;
        act.safety_margin = 3.0;
        break;
    }

    return act;
}

/* ══════════════════════════════════════════════════════════ */
/*  Supervisor API — 健康监控 + 自动递进                          */
/* ══════════════════════════════════════════════════════════ */

void degrade_supervisor_record_heartbeat(const char* node_name, int64_t now_ms) {
    if (!node_name) return;

    /* 找已有记录 */
    int idx = -1;
    for (int i = 0; i < g_supervisor.node_count; i++) {
        if (strncmp(g_supervisor.nodes[i].name, node_name,
                    DEGRADE_NODE_NAME_LEN) == 0) {
            idx = i;
            break;
        }
    }

    /* 新节点注册 */
    if (idx < 0) {
        if (g_supervisor.node_count >= DEGRADE_MAX_NODES) {
            /* 表满必须**出声**：静默 return 会让该节点永远不被监控，而运维
             * 侧看到的是"心跳都健康"这种假绿。只在前若干次打日志防刷屏。 */
            static int warned = 0;
            if (warned < 5) {
                LOG_ERROR("degrade", "supervisor node table full (%d); heartbeat "
                          "from '%s' DROPPED — this node is NOT being watched",
                          DEGRADE_MAX_NODES, node_name);
                warned++;
            }
            return;
        }
        idx = g_supervisor.node_count++;
        snprintf(g_supervisor.nodes[idx].name, sizeof(g_supervisor.nodes[idx].name),
                 "%s", node_name);
    }

    g_supervisor.nodes[idx].last_heartbeat_ms = now_ms;
    g_supervisor.nodes[idx].seen = true;
}

static int reason_for_node(const char* name) {
    if (!name) return DEGRADE_REASON_CONTROL_TO;
    /* 感知链路的超时归到 SENSOR_TO，规划/控制归各自原因码，其余归 CONTROL_TO。
     * 为什么要把感知链路单列：sensor_model / perception / object_tracker 掉线时
     * 报 "control_timeout" 会把人指向错误的层（control 明明在跑）。 */
    if (strcmp(name, "planning_node") == 0) return DEGRADE_REASON_PLANNING_TO;
    if (strcmp(name, "fusion_node") == 0)   return DEGRADE_REASON_FUSION_TO;
    if (strcmp(name, "sensor_model_node") == 0 ||
        strcmp(name, "perception_node") == 0 ||
        strcmp(name, "object_tracker_node") == 0) return DEGRADE_REASON_SENSOR_TO;
    return DEGRADE_REASON_CONTROL_TO;
}

void degrade_supervisor_tick(int64_t now_ms) {
    /* 时基守卫：now 倒退说明调用方接错了时钟源（仿真重置/混用），
     * 忽略这一 tick，绝不把全员年龄 clamp 成 0 判健康。 */
    if (g_tick_seen && now_ms < g_last_tick_ms) return;
    g_tick_seen = true;
    g_last_tick_ms = now_ms;

    /* 统计各节点超时状态 */
    int timeout_count = 0;
    int lost_count = 0;
    for (int i = 0; i < g_supervisor.node_count; i++) {
        DegradeNodeEntry* e = &g_supervisor.nodes[i];
        if (!e->seen) continue;

        int64_t age = now_ms - e->last_heartbeat_ms;
        if (age < 0) age = 0;

        if (age > DEGRADE_HB_TIMEOUT_MS) {
            if (e->timeout_since_ms == 0)
                e->timeout_since_ms = now_ms;
        } else {
            e->timeout_since_ms = 0;
        }

        /* 超过阈值后再持续 DEGRADE_HB_CONFIRM_MS 才确认，去抖不依赖 tick 频率。 */
        if (e->timeout_since_ms != 0 &&
            now_ms - e->timeout_since_ms >= DEGRADE_HB_CONFIRM_MS)
            timeout_count++;
        if (age > DEGRADE_HB_LOST_MS) lost_count++;
    }

    /* 自动恢复（恢复分权）：全员心跳健康持续 DEGRADE_RECOVERY_HEALTHY_MS
     * 后，只清心跳类 L1/L2 记账。collision/localization/manual 等非心跳
     * 来源与 L3 不在此清——心跳正常不等于碰撞/定位风险消失，L3 必须走
     * 停稳门禁或触发方显式恢复。没有这条，supervisor 只升不降，一次
     * 瞬时抖动就把系统钉死到重启；但恢复绝不许清错对象。 */
    bool recoverable = false;
    for (int r = 1; r <= DEGRADE_REASON_MAX; r++) {
        if (g_reason_level[r] >= DEGRADE_L1 &&
            g_reason_level[r] <= DEGRADE_L2 &&
            degrade_reason_is_heartbeat_class(r))
            recoverable = true;
    }
    if (timeout_count == 0 && lost_count == 0 && recoverable) {
        if (!g_healthy_tracking) {
            g_healthy_tracking = true;
            g_healthy_since_ms = now_ms;
        } else if (now_ms - g_healthy_since_ms > DEGRADE_RECOVERY_HEALTHY_MS) {
            for (int r = 1; r <= DEGRADE_REASON_MAX; r++) {
                if (g_reason_level[r] >= DEGRADE_L1 &&
                    g_reason_level[r] <= DEGRADE_L2 &&
                    degrade_reason_is_heartbeat_class(r)) {
                    g_reason_level[r] = DEGRADE_L0;
                    g_reason_since_ms[r] = 0;
                }
            }
            g_healthy_tracking = false;
            recompute_projection();
            return;
        }
    } else {
        g_healthy_tracking = false;
    }

    /* 递进策略（按来源记账，set_level_at 自带同源只升不降） */
    if (lost_count >= 2) {
        /* 多节点失联 → L3。原因取第一个失联节点，不再一律报 planning。 */
        int reason = DEGRADE_REASON_HEARTBEAT;
        for (int i = 0; i < g_supervisor.node_count; i++) {
            const DegradeNodeEntry* e = &g_supervisor.nodes[i];
            if (e->seen && now_ms - e->last_heartbeat_ms > DEGRADE_HB_LOST_MS) {
                reason = reason_for_node(e->name);
                break;
            }
        }
        degrade_set_level_at(DEGRADE_L3, reason, now_ms);
    } else if (lost_count >= 1) {
        int reason = DEGRADE_REASON_CONTROL_TO;
        for (int i = 0; i < g_supervisor.node_count; i++) {
            const DegradeNodeEntry* e = &g_supervisor.nodes[i];
            if (e->seen && now_ms - e->last_heartbeat_ms > DEGRADE_HB_LOST_MS) {
                reason = reason_for_node(e->name);
                break;
            }
        }
        degrade_set_level_at(DEGRADE_L2, reason, now_ms);
    } else if (timeout_count >= 2) {
        /* 多节点超时确认 → L2，原因取第一个确认超时节点。 */
        int reason = DEGRADE_REASON_CONTROL_TO;
        for (int i = 0; i < g_supervisor.node_count; i++) {
            const DegradeNodeEntry* e = &g_supervisor.nodes[i];
            if (e->timeout_since_ms != 0 &&
                now_ms - e->timeout_since_ms >= DEGRADE_HB_CONFIRM_MS) {
                reason = reason_for_node(e->name);
                break;
            }
        }
        degrade_set_level_at(DEGRADE_L2, reason, now_ms);
    } else if (timeout_count >= 1) {
        int reason = DEGRADE_REASON_CONTROL_TO;
        for (int i = 0; i < g_supervisor.node_count; i++) {
            const DegradeNodeEntry* e = &g_supervisor.nodes[i];
            if (e->timeout_since_ms != 0 &&
                now_ms - e->timeout_since_ms >= DEGRADE_HB_CONFIRM_MS) {
                reason = reason_for_node(e->name);
                break;
            }
        }
        degrade_set_level_at(DEGRADE_L1, reason, now_ms);
    }
}

int degrade_supervisor_summary(char* buf, int buf_size) {
    if (!buf || buf_size <= 0) return -1;

    int level  = (int)FLOW_ATOMIC_LOAD(&g_degrade.degrade_level);
    int reason = (int)FLOW_ATOMIC_LOAD(&g_degrade.degrade_reason);

    int pos = snprintf(buf, buf_size,
        "degrade: level=%d reason=%s nodes=%d",
        level, degrade_reason_name(reason), g_supervisor.node_count);

    for (int i = 0; i < g_supervisor.node_count && pos < buf_size - 30; i++) {
        pos += snprintf(buf + pos, buf_size - pos,
                        " %s=%lldms",
                        g_supervisor.nodes[i].name,
                        (long long)(g_supervisor.nodes[i].last_heartbeat_ms > 0
                                    ? g_supervisor.nodes[i].last_heartbeat_ms : 0));
    }

    return 0;
}

const char* degrade_reason_name(int reason) {
    switch (reason) {
        case DEGRADE_REASON_PLANNING_TO:  return "planning_timeout";
        case DEGRADE_REASON_CONTROL_TO:   return "control_timeout";
        case DEGRADE_REASON_FUSION_TO:    return "fusion_timeout";
        case DEGRADE_REASON_SENSOR_TO:    return "sensor_timeout";
        case DEGRADE_REASON_LARGE_CTE:    return "large_cte";
        case DEGRADE_REASON_COLLISION:    return "collision_risk";
        case DEGRADE_REASON_LOCALIZATION: return "localization_lost";
        case DEGRADE_REASON_MANUAL:       return "manual";
        case DEGRADE_REASON_HEARTBEAT:    return "heartbeat_lost";
        case DEGRADE_REASON_NONE:         return "none";
        default:                          return "unknown";
    }
}

int degrade_supervisor_node_count(void) {
    return g_supervisor.node_count;
}

int degrade_supervisor_node_health(DegradeNodeHealth* out, int max, int64_t now_ms) {
    /* 头文件承诺 out 可为 NULL（仅取数量），旧实现直接解引用会崩。 */
    if (!out || max <= 0) return g_supervisor.node_count;
    int n = g_supervisor.node_count;
    if (n > max) n = max;
    for (int i = 0; i < n; i++) {
        const DegradeNodeEntry* e = &g_supervisor.nodes[i];
        DegradeNodeHealth* h = &out[i];
        memset(h, 0, sizeof(*h));
        snprintf(h->name, sizeof(h->name), "%s", e->name);
        h->last_heartbeat_ms = e->seen ? e->last_heartbeat_ms : 0;
        if (!e->seen) {
            h->age_ms = -1;
        } else {
            int64_t age = now_ms - e->last_heartbeat_ms;
            h->age_ms = age < 0 ? 0 : age;
        }
        /* 与 degrade_supervisor_tick 的确认条件保持一致（同一组阈值宏）。 */
        h->timed_out = (e->timeout_since_ms != 0 &&
                        now_ms - e->timeout_since_ms >= DEGRADE_HB_CONFIRM_MS);
        h->lost = (h->age_ms > DEGRADE_HB_LOST_MS);
    }
    return n;
}
