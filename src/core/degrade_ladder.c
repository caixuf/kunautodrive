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
#include <pthread.h>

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
/* Windows 读也走锁：裸读在多写者下可读到半写值（R3 评审点名）。 */
#define FLOW_ATOMIC_LOAD(ptr)                                             \
    ({ pthread_mutex_lock(&g_degrade_atomic_mutex);                       \
       __typeof__(*(ptr) + 0) _r = *(ptr);                                \
       pthread_mutex_unlock(&g_degrade_atomic_mutex); _r; })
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
    .projection_seq         = 0,
};

/* ══════════════════════════════════════════════════════════ */
/*  Supervisor 内部状态                                          */
/* ══════════════════════════════════════════════════════════ */

typedef struct {
    char    name[DEGRADE_NODE_NAME_LEN];
    int64_t last_heartbeat_ms;  /* 上次心跳 (monotonic 墙钟 ms) */
    int64_t timeout_since_ms;
    bool    seen;               /* 是否收到过心跳（与 last==0 区分：t=0 也是合法心跳） */
    bool    expected;           /* 期望节点注册表（R6）：应上报而未上报也可见 */
    int64_t expected_since_ms;  /* 期望登记时刻（启动宽限自此计） */
    bool    expected_legacy;    /* 旧式无身份登记份额（R7 所有权） */
    int     expected_token_refs;/* token claim 份额数（R7） */
} DegradeNodeEntry;

static struct {
    DegradeNodeEntry nodes[DEGRADE_MAX_NODES];
    int              node_count;
} g_supervisor;

/* 期望登记 token 注册表（R7）：token -> 节点名，release 凭此核对
 * 所有权。双 monitor 各 claim 一份、引用计数，cleanup 只释放自己
 * 那份，摘不掉在跑一方的期望表。 */
#define DEGRADE_EXPECTED_MAX_CLAIMS 128
static struct {
    uint64_t token;
    char     name[DEGRADE_NODE_NAME_LEN];
} g_expected_claims[DEGRADE_EXPECTED_MAX_CLAIMS];
static uint64_t g_expected_next_token = 1;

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
static int     g_healthy_observations;   /* 健康窗内健康 tick 观测次数 */
static int64_t g_healthy_last_obs_ms;    /* 上次计数的观测时刻（同 now 重复 tick 不重复计数） */

/* 已持 g_degrade_mutex（或初始化期）。健康窗重置的唯一落点：
 * 追踪标志、观测计数一起清，防残留观测数让新窗提前攒够。 */
static void healthy_window_reset_locked(void) {
    g_healthy_tracking = false;
    g_healthy_observations = 0;
    g_healthy_last_obs_ms = 0;
}
static int64_t g_last_tick_ms;
static bool    g_last_tick_seen;

/* 全局串行化（R3）：记账表 / supervisor 表 / 投影 / 时基守卫 / 健康窗
 * 共用一把 mutex。旧版 projection_seq 奇偶门在多写者下不成立（两写者
 * 交错可让 seq 回到偶数而字段跨代混合），snapshot 重试耗尽还返回撕裂
 * 读。锁内完成"改记账+重算投影"，snapshot 锁内拷贝，必然同代自洽。
 * 内部 *_locked 函数假定已持锁，公开 API 是加锁包装，tick 内部调用
 * set_level 走 locked 版避免自死锁。临界区只做表操作与投影重算，
 * 不调用外部回调；日志走限频路径。 */
static pthread_mutex_t g_degrade_mutex = PTHREAD_MUTEX_INITIALIZER;

/* 共享时基守卫（R2 建、R3 锚墙钟）：tick / 恢复 / 心跳 / set_level_at
 * 共用同一参考——见过的最大可信 now_ms。旧版只有 tick 有守卫，恢复
 * API 裸奔：degrade_recover_stalled(0) 能绕过新鲜度门禁清掉心跳类 L3
 * （可靠性席探针实锤），未来心跳能把年龄 clamp 成 0 长期装新鲜。
 * R2 的离谱判定要求 now 同时超墙钟+容忍窗且超参考+容忍窗，于是每次
 * 传参考+容忍窗都不离谱、参考被一步步棘轮推到任意未来（FAST_TIME
 * 仿真时钟小步加速正是此形态），毒化后真实 tick 全被当倒退忽略。
 * R3 规则（容忍窗 DEGRADE_TIMEBASE_SKEW_MS）：
 *   - 离谱未来只锚真实 monotonic 墙钟：now > 墙钟+容忍窗即离谱，
 *     与参考无关；守卫参考永不超过真实墙钟（observe 封顶），棘轮
 *     上限钉死，真实 tick 永不被毒化参考判倒退；
 *   - 恢复类 now 过去/未来超窗 → 拒绝 + 计数 + 限频日志；无活跃
 *     reason 的恢复不推进参考（不活跃调用不许当棘轮把手）；
 *   - tick 过去 → 忽略 + 计数；tick 未来跳变在墙钟+容忍窗内是真实
 *     流逝/暂停恢复 → 接受（判龄用传入 now，参考封顶墙钟）；
 *   - 心跳离谱未来 → 钳制 + 计数；心跳不回退已存值，过去心跳被
 *     忽略同样计数出声；
 *   - set_level_at 是升级方向（fail-safe），永不因时基拒绝，只钳制
 *     证据时间戳；同级/低级重复触发不推进参考。 */
static int64_t g_timebase_ref_ms;
static bool    g_timebase_seen;
static int64_t g_timebase_rejects;

/* monitor 声明的 tick 周期（0=未声明，单所有者槽）。稀疏门相对
 * 声明周期判定，见 degrade_supervisor_declare_tick_period_ms()。
 * R6 身份锁：token claim 引用计数 + 旧式无身份声明标志分开记账，
 * 声明值在任一份额存续期间保留；非所有者无 token 清不掉。 */
static int64_t  g_tick_period_ms;
static int      g_tick_period_token_claims;
static bool     g_tick_period_legacy_claim;
static uint64_t g_tick_period_tokens[8];
static uint64_t g_tick_period_next_token = 1;

/* 临界区内不打日志（R4）：拒绝/表满只计数并登记待发日志，公开 API
 * 解锁后 flush——日志阻塞（文件 IO）不得拖住 control 的 snapshot。
 * 多次拒绝只发最后一条，计数仍精确。pending 由 g_degrade_mutex 保护，
 * flush 锁内拷贝清零、锁外打印。 */
static struct {
    bool        pending;
    const char* what;
    int64_t     now_ms;
    int64_t     ref_ms;
    int64_t     rejects;
} g_timebase_log;
static struct {
    bool pending;
    char name[DEGRADE_NODE_NAME_LEN];
} g_table_full_log;
static int g_table_full_warned;

static void flush_degrade_logs(void) {
    pthread_mutex_lock(&g_degrade_mutex);
    bool tb_pending = g_timebase_log.pending;
    const char* what = g_timebase_log.what;
    int64_t now_ms = g_timebase_log.now_ms;
    int64_t ref_ms = g_timebase_log.ref_ms;
    int64_t rejects = g_timebase_log.rejects;
    g_timebase_log.pending = false;
    bool full_pending = g_table_full_log.pending;
    char full_name[DEGRADE_NODE_NAME_LEN];
    snprintf(full_name, sizeof(full_name), "%s", g_table_full_log.name);
    g_table_full_log.pending = false;
    pthread_mutex_unlock(&g_degrade_mutex);
    if (tb_pending) {
        LOG_ERROR("degrade", "timebase guard rejected %s now_ms=%lld "
                  "(ref=%lld skew_tol=%dms rejects=%lld) — clock source "
                  "miswired? refusing to judge freshness on a broken clock",
                  what, (long long)now_ms, (long long)ref_ms,
                  DEGRADE_TIMEBASE_SKEW_MS, (long long)rejects);
    }
    if (full_pending) {
        LOG_ERROR("degrade", "supervisor node table full (%d); heartbeat "
                  "from '%s' DROPPED — this node is NOT being watched",
                  DEGRADE_MAX_NODES, full_name);
    }
}

/* 已持 g_degrade_mutex。 */
static void timebase_reject(const char* what, int64_t now_ms) {
    g_timebase_rejects++;
    if (g_timebase_rejects <= 5 || (g_timebase_rejects % 100) == 0) {
        g_timebase_log.pending = true;
        g_timebase_log.what = what;
        g_timebase_log.now_ms = now_ms;
        g_timebase_log.ref_ms = g_timebase_ref_ms;
        g_timebase_log.rejects = g_timebase_rejects;
    }
}

/* 已持 g_degrade_mutex。本进程是否收到过任一心跳——期望缺席判死
 * 的作用域证明：supervisor 表是同进程状态，multi 进程模式下
 * monitor 进程表恒空（心跳在各节点自己进程里），无此证明时把
 * 期望节点全判缺席是把跨进程不可见误判成全队死亡。 */
static bool any_heartbeat_seen_locked(void) {
    for (int i = 0; i < g_supervisor.node_count; i++)
        if (g_supervisor.nodes[i].seen) return true;
    return false;
}

/* 已持 g_degrade_mutex。条目有效年龄：已上报 = 心跳年龄（负年龄
 * 如实保留）；期望未上报 = 宽限后缺席时长（宽限内 <=0 不判死，
 * 作用域未证明时返回 false 不计数）。 */
static bool entry_effective_age_locked(const DegradeNodeEntry* e,
                                       int64_t now_ms, int64_t* age_out) {
    if (e->seen) {
        *age_out = now_ms - e->last_heartbeat_ms;
        return true;
    }
    if (!e->expected || !any_heartbeat_seen_locked()) return false;
    int64_t age = now_ms - (e->expected_since_ms +
                            DEGRADE_EXPECTED_STARTUP_GRACE_MS);
    /* 宽限内不计数（R7）：负年龄哨兵只属于未来心跳。旧版把宽限
     * 内负年龄喂给 tick 的 age<0 超时分支，周期 tick 下慢启动节点
     * 在宽限内即被判 node_timeout——宽限反成误降级触发器。 */
    if (age <= 0) return false;
    *age_out = age;
    return true;
}

/* 已持 g_degrade_mutex。有效稀疏门：声明周期的两倍与下限取大，
 * 声明周期封顶 DEGRADE_TICK_PERIOD_MAX_MS。 */
static int64_t tick_max_gap_locked(void) {
    int64_t period = g_tick_period_ms;
    if (period > DEGRADE_TICK_PERIOD_MAX_MS)
        period = DEGRADE_TICK_PERIOD_MAX_MS;
    int64_t gate = 2 * period;
    return gate > DEGRADE_TICK_MAX_GAP_MS ? gate
                                          : DEGRADE_TICK_MAX_GAP_MS;
}

static int64_t timebase_real_ms(void) {
    return (int64_t)(clock_now_monotonic_wall_us() / 1000);
}

/* now 超真实 monotonic 墙钟+容忍窗 = 时基误接（realtime epoch、仿真
 * 时钟加速越过墙钟等）。只锚墙钟、不看参考：参考可被步进毒化，墙钟
 * 不能。合成时间（测试/回放的小时间轴）远小于墙钟，不触发；真实
 * 调用方 now≈墙钟，不触发。 */
static bool timebase_absurd_future(int64_t now_ms) {
    return now_ms > timebase_real_ms() + DEGRADE_TIMEBASE_SKEW_MS;
}

static void timebase_observe(int64_t now_ms) {
    /* 参考封顶真实墙钟：容忍窗内的未来值可用于判龄（方向 fail-safe），
     * 但不许把参考推过墙钟，否则真实 tick 会被判倒退、判死被 wedge。 */
    int64_t real_ms = timebase_real_ms();
    if (now_ms > real_ms) now_ms = real_ms;
    if (!g_timebase_seen || now_ms > g_timebase_ref_ms) {
        g_timebase_ref_ms = now_ms;
        g_timebase_seen = true;
    }
}

/* 恢复类 API 的守卫：通过返回有效 now（不小于参考，防过去 now 把年龄
 * 算小掩盖死节点），拒绝返回 -1。 */
static int64_t timebase_guard_recovery(const char* what, int64_t now_ms) {
    if (timebase_absurd_future(now_ms)) {
        timebase_reject(what, now_ms);
        return -1;
    }
    if (g_timebase_seen) {
        if (now_ms < g_timebase_ref_ms - DEGRADE_TIMEBASE_SKEW_MS ||
            now_ms > g_timebase_ref_ms + DEGRADE_TIMEBASE_SKEW_MS) {
            timebase_reject(what, now_ms);
            return -1;
        }
    }
    timebase_observe(now_ms);
    return now_ms > g_timebase_ref_ms ? now_ms : g_timebase_ref_ms;
}

/* ══════════════════════════════════════════════════════════ */
/*  全局状态 API                                                  */
/* ══════════════════════════════════════════════════════════ */

const DegradeState* degrade_global_state(void) {
    return &g_degrade;
}

bool degrade_reason_is_heartbeat_class(int reason) {
    switch (reason) {
        case DEGRADE_REASON_PLANNING_TO:
        case DEGRADE_REASON_CONTROL_TO:
        case DEGRADE_REASON_FUSION_TO:
        case DEGRADE_REASON_SENSOR_TO:
        case DEGRADE_REASON_HEARTBEAT:
        case DEGRADE_REASON_NODE_TO:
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

    /* 调用方已持 g_degrade_mutex：改记账与重算投影在同一临界区，
     * snapshot 锁内拷贝必然同代。seq 仅作代际标记。 */
    int64_t seq = (int64_t)FLOW_ATOMIC_LOAD(&g_degrade.projection_seq);
    FLOW_ATOMIC_STORE(&g_degrade.projection_seq, seq + 1);  /* 奇=写入中 */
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
    FLOW_ATOMIC_STORE(&g_degrade.projection_seq, seq + 2);  /* 偶=稳定 */
}

void degrade_snapshot(DegradeState* out) {
    if (!out) return;
    /* 与写者同一把锁：拷贝必然同代自洽，无重试、无撕裂兜底。 */
    pthread_mutex_lock(&g_degrade_mutex);
    out->degrade_level = (int32_t)FLOW_ATOMIC_LOAD(&g_degrade.degrade_level);
    out->degrade_reason = (int32_t)FLOW_ATOMIC_LOAD(&g_degrade.degrade_reason);
    out->degrade_timestamp_ms =
        (int64_t)FLOW_ATOMIC_LOAD(&g_degrade.degrade_timestamp_ms);
    out->l1_disable_lane_change =
        (int32_t)FLOW_ATOMIC_LOAD(&g_degrade.l1_disable_lane_change);
    out->l1_speed_limit = (double)FLOW_ATOMIC_LOAD(&g_degrade.l1_speed_limit);
    out->l1_safety_margin =
        (double)FLOW_ATOMIC_LOAD(&g_degrade.l1_safety_margin);
    out->projection_seq =
        (int64_t)FLOW_ATOMIC_LOAD(&g_degrade.projection_seq);
    pthread_mutex_unlock(&g_degrade_mutex);
}

int64_t degrade_timebase_reject_count(void) {
    pthread_mutex_lock(&g_degrade_mutex);
    int64_t n = g_timebase_rejects;
    pthread_mutex_unlock(&g_degrade_mutex);
    return n;
}

/* 已持 g_degrade_mutex。 */
static void degrade_set_level_at_locked(int level, int reason, int64_t now_ms) {
    if (level <= DEGRADE_L0 || level > DEGRADE_L3) return;
    if (reason <= DEGRADE_REASON_NONE || reason > DEGRADE_REASON_MAX) return;

    /* 同一来源只升不降；重复同级/低级触发不刷新触发时刻（证据时间
     * 不漂移），也不推进守卫参考——无效果调用不许当棘轮把手。 */
    if (level <= g_reason_level[reason]) return;

    /* 升级是 fail-safe 方向，永不因时基拒绝；但离谱未来值不许污染
     * 守卫参考/证据时间戳，钳制到参考（无参考则钳制到真实墙钟）。 */
    if (timebase_absurd_future(now_ms)) {
        timebase_reject("set_level_at(clamped)", now_ms);
        now_ms = g_timebase_seen ? g_timebase_ref_ms : timebase_real_ms();
    }
    timebase_observe(now_ms);

    g_reason_level[reason] = level;
    g_reason_since_ms[reason] = now_ms;
    healthy_window_reset_locked();
    recompute_projection();
}

void degrade_set_level_at(int level, int reason, int64_t now_ms) {
    pthread_mutex_lock(&g_degrade_mutex);
    degrade_set_level_at_locked(level, reason, now_ms);
    pthread_mutex_unlock(&g_degrade_mutex);
    flush_degrade_logs();
}

void degrade_set_level(int level, int reason) {
    degrade_set_level_at(level, reason,
                         (int64_t)(clock_now_monotonic_wall_us() / 1000));
}

bool degrade_recover_reason(int reason, int64_t now_ms) {
    if (reason <= DEGRADE_REASON_NONE || reason > DEGRADE_REASON_MAX)
        return false;
    /* 接口分权：心跳类恢复必须由心跳健康窗口/停稳新鲜度门禁证明，
     * 不许触发方一句话清掉（谁都能清心跳类 = 新鲜度门禁形同虚设）。 */
    if (degrade_reason_is_heartbeat_class(reason)) return false;
    pthread_mutex_lock(&g_degrade_mutex);
    /* 不活跃的恢复先返回、不碰守卫：旧版先过守卫推进参考，重复调用
     * 不活跃 reason 也能把参考一步步棘轮推向未来。 */
    if (g_reason_level[reason] <= DEGRADE_L0) {
        pthread_mutex_unlock(&g_degrade_mutex);
        flush_degrade_logs();
        return false;
    }
    if (timebase_guard_recovery("recover_reason", now_ms) < 0) {
        pthread_mutex_unlock(&g_degrade_mutex);
        flush_degrade_logs();
        return false;
    }
    g_reason_level[reason] = DEGRADE_L0;
    g_reason_since_ms[reason] = 0;
    healthy_window_reset_locked();
    recompute_projection();
    pthread_mutex_unlock(&g_degrade_mutex);
    flush_degrade_logs();
    return true;
}

/* 全部已注册/期望节点心跳是否新鲜（年龄 <= 超时阈值）。期望未
 * 上报条目一律不新鲜（含启动宽限内：宽限只免判死升级，不证明
 * 在场，停稳门禁不许靠宽限清降级）。 */
static bool all_heartbeats_fresh(int64_t now_ms) {
    /* 空表按不新鲜：没人上报不等于全员健康（与 health 空表假绿同族）。 */
    if (g_supervisor.node_count <= 0) return false;
    for (int i = 0; i < g_supervisor.node_count; i++) {
        const DegradeNodeEntry* e = &g_supervisor.nodes[i];
        if (!e->seen) return false;
        int64_t age = now_ms - e->last_heartbeat_ms;
        /* 年龄为负（未来心跳）按不新鲜，不许 clamp 成 0 装健康。 */
        if (age < 0 || age > DEGRADE_HB_TIMEOUT_MS) return false;
    }
    return true;
}

bool degrade_recover_stalled(int64_t now_ms) {
    pthread_mutex_lock(&g_degrade_mutex);
    bool any_active = false;
    for (int r = 1; r <= DEGRADE_REASON_MAX; r++) {
        if (g_reason_level[r] <= DEGRADE_L0) continue;
        any_active = true;
        if (r == DEGRADE_REASON_COLLISION) continue;
        if (degrade_reason_is_heartbeat_class(r)) continue;
        /* localization / manual / large_cte：停稳不证明条件消失。 */
        pthread_mutex_unlock(&g_degrade_mutex);
        flush_degrade_logs();
        return false;
    }
    /* 无活跃降级不碰守卫（防不活跃调用棘轮推进参考）。 */
    if (!any_active) {
        pthread_mutex_unlock(&g_degrade_mutex);
        flush_degrade_logs();
        return false;
    }
    /* 时基守卫：过去 now（如探针 recover_stalled(0)）会把死节点年龄
     * 算成负数绕过新鲜度门禁，未来超窗同样拒绝。 */
    now_ms = timebase_guard_recovery("recover_stalled", now_ms);
    if (now_ms < 0) {
        pthread_mutex_unlock(&g_degrade_mutex);
        flush_degrade_logs();
        return false;
    }
    /* 全员新鲜一律要求，与活跃 reason 类别无关（R4）：旧版只在心跳类
     * 记账在场时查新鲜度，control 死后 tick 没跑过（无心跳类账）时
     * collision 照样被停稳清掉——清不清取决于 tick 是否恰好跑过。
     * 空表同样拒绝（all_heartbeats_fresh 空表为 false）：没收到过任何
     * 心跳时系统处于盲区，collision 只能由触发方 recover_reason 清。 */
    if (!all_heartbeats_fresh(now_ms)) {
        pthread_mutex_unlock(&g_degrade_mutex);
        flush_degrade_logs();
        return false;
    }
    for (int r = 1; r <= DEGRADE_REASON_MAX; r++) {
        g_reason_level[r] = DEGRADE_L0;
        g_reason_since_ms[r] = 0;
    }
    healthy_window_reset_locked();
    recompute_projection();
    pthread_mutex_unlock(&g_degrade_mutex);
    flush_degrade_logs();
    return true;
}

/* ══════════════════════════════════════════════════════════ */
/*  各层消费 API                                                  */
/* ══════════════════════════════════════════════════════════ */

DegradeAction degrade_layer_action(void) {
    DegradeState snap;
    degrade_snapshot(&snap);  /* 一组自洽投影，不读跨代撕裂组合 */
    int level  = (int)snap.degrade_level;
    int reason = (int)snap.degrade_reason;
    double speed_limit = snap.l1_speed_limit;
    double safety_margin = snap.l1_safety_margin;
    int disable_lc = (int)snap.l1_disable_lane_change;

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
    pthread_mutex_lock(&g_degrade_mutex);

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
             * 侧看到的是"心跳都健康"这种假绿。只在前若干次登记待发日志
             * 防刷屏，解锁后 flush（临界区内不打日志）。 */
            if (g_table_full_warned < 5) {
                g_table_full_log.pending = true;
                snprintf(g_table_full_log.name,
                         sizeof(g_table_full_log.name), "%s", node_name);
                g_table_full_warned++;
            }
            pthread_mutex_unlock(&g_degrade_mutex);
            flush_degrade_logs();
            return;
        }
        idx = g_supervisor.node_count++;
        snprintf(g_supervisor.nodes[idx].name, sizeof(g_supervisor.nodes[idx].name),
                 "%s", node_name);
    }

    /* 未来心跳分三档：
     *   - 离谱未来（超真实墙钟+容忍窗，误接 epoch/仿真加速越界）：
     *     钳制到守卫参考（无参考则真实墙钟），不许原样存入让年龄
     *     长期为负装新鲜，也不许毒化守卫参考；旧版钳参考+容忍窗，
     *     存入的未来值让真实心跳随后 1s 内全被判过去忽略、活节点
     *     被误判超时（R4 改钳参考本身）；
     *   - 超参考+容忍窗但在墙钟+容忍窗内：真实时间流逝（tick 暂停/
     *     稀疏采样），推进守卫参考（封顶墙钟）——钳制它会把活节点
     *     误判失联；
     *   - 容忍窗内未来：原样存入但不推进参考，年龄为负按不新鲜，
     *     参考追上后自然转正。 */
    bool clamped = false;
    if (timebase_absurd_future(now_ms)) {
        timebase_reject("heartbeat(clamped)", now_ms);
        now_ms = g_timebase_seen ? g_timebase_ref_ms
                                 : timebase_real_ms();
        clamped = true;
    } else if (!g_timebase_seen ||
               now_ms > g_timebase_ref_ms + DEGRADE_TIMEBASE_SKEW_MS) {
        timebase_observe(now_ms);
    }
    /* 心跳不回退：乱序/误接时钟的旧心跳不许覆盖已存的新心跳；被忽略
     * 的过去心跳计数出声——时基误接的早期信号不能静默。 */
    if (!g_supervisor.nodes[idx].seen ||
        now_ms > g_supervisor.nodes[idx].last_heartbeat_ms) {
        g_supervisor.nodes[idx].last_heartbeat_ms = now_ms;
    } else if (now_ms < g_supervisor.nodes[idx].last_heartbeat_ms &&
               !clamped) {
        /* 已钳制的离谱心跳不重复计数：一次误接只报一次。 */
        timebase_reject("heartbeat(past,ignored)", now_ms);
    }
    g_supervisor.nodes[idx].seen = true;
    pthread_mutex_unlock(&g_degrade_mutex);
    flush_degrade_logs();
}

static int reason_for_node(const char* name) {
    if (!name) return DEGRADE_REASON_NODE_TO;
    /* 感知链路的超时归到 SENSOR_TO，规划/控制归各自原因码，其余归 CONTROL_TO。
     * 为什么要把感知链路单列：sensor_model / perception / object_tracker 掉线时
     * 报 "control_timeout" 会把人指向错误的层（control 明明在跑）。 */
    if (strcmp(name, "planning_node") == 0) return DEGRADE_REASON_PLANNING_TO;
    if (strcmp(name, "control_node") == 0)  return DEGRADE_REASON_CONTROL_TO;
    if (strcmp(name, "fusion_node") == 0)   return DEGRADE_REASON_FUSION_TO;
    if (strcmp(name, "sensor_model_node") == 0 ||
        strcmp(name, "perception_node") == 0 ||
        strcmp(name, "object_tracker_node") == 0) return DEGRADE_REASON_SENSOR_TO;
    /* safety_control/behavior_planner/其余节点：独立通用原因码，
     * 不再错报 control_timeout 把人指向错误的层。 */
    return DEGRADE_REASON_NODE_TO;
}

/* 已持 g_degrade_mutex。 */
static void degrade_supervisor_tick_locked(int64_t now_ms) {
    /* 共享时基守卫：now 倒退说明调用方接错了时钟源（仿真重置/混用），
     * 忽略这一 tick，绝不把全员年龄 clamp 成 0 判健康；与真实墙钟
     * 相差离谱的未来 now 同样拒绝，防一 tick 毒化守卫参考后全员
     * 真实 tick 都被当倒退忽略。未来跳变在真实墙钟内是暂停后恢复，
     * 接受并推进参考（拒绝会把守卫永久 wedge 住）。 */
    if (timebase_absurd_future(now_ms)) {
        timebase_reject("tick", now_ms);
        return;
    }
    /* 倒退 tick 忽略且计数：持续倒退是时基误接的早期信号，必须出声。 */
    if (g_timebase_seen && now_ms < g_timebase_ref_ms) {
        timebase_reject("tick(past,ignored)", now_ms);
        return;
    }
    /* 稀疏 tick 重置健康窗（可靠性席探针实锤）：健康观测一次后 monitor
     * 停摆 10s、末尾一帧新鲜心跳就自动恢复，"持续健康 3s"只验了首尾
     * 时间戳差。间隔超过有效稀疏门说明中间无人观测，本 tick 只能作为
     * 新健康窗的起点。有效门相对声明周期（R4）：embedded 1Hz tick
     * 间隔 1000ms 是正常周期不是稀疏，不声明周期则门为 500ms 下限、
     * 健康窗每 tick 重置、自动恢复永死。 */
    if (g_last_tick_seen &&
        now_ms - g_last_tick_ms > tick_max_gap_locked()) {
        healthy_window_reset_locked();
    }
    g_last_tick_ms = now_ms;
    g_last_tick_seen = true;
    timebase_observe(now_ms);

    /* 统计各节点超时状态 */
    int timeout_count = 0;
    int lost_count = 0;
    for (int i = 0; i < g_supervisor.node_count; i++) {
        DegradeNodeEntry* e = &g_supervisor.nodes[i];
        int64_t age;
        /* 期望未上报条目同阈值判死（宽限后、作用域已证明时）；
         * 非期望未上报条目不存在，作用域未证明时不计数。 */
        if (!entry_effective_age_locked(e, now_ms, &age)) {
            /* 宽限内期望缺席不得预置/残留确认窗（R7）。 */
            if (!e->seen && e->expected) e->timeout_since_ms = 0;
            continue;
        }

        /* 年龄为负（未来心跳）按不新鲜：进入超时确认窗，不 clamp 装健康。
         * 合法毫秒级采样偏差会在确认窗（150ms）内被下一 tick 纠正。 */
        if (age < 0 || age > DEGRADE_HB_TIMEOUT_MS) {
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
    /* 在场证明（R8，架构席硬伤）：timeout/lost 为零不等于全员健康
     * ——期望节点宽限内从未上报、作用域未证明、甚至全队零心跳时
     * 两计数同为零，旧版健康窗照样累计并自动清心跳类 L1，与停稳
     * 门禁"宽限只免判死、不证明在场"自相矛盾。健康观测须与停稳
     * 同一语义：至少一名已上报、期望无未上报条目、已上报心跳
     * 全部新鲜（all_heartbeats_fresh 空表/未上报/陈旧/未来心跳
     * 一律 false）。不满足即重置健康窗，不累计。 */
    bool presence_proven = all_heartbeats_fresh(now_ms);
    if (timeout_count == 0 && lost_count == 0 && recoverable &&
        presence_proven) {
        if (!g_healthy_tracking) {
            g_healthy_tracking = true;
            g_healthy_since_ms = now_ms;
            g_healthy_observations = 1;
            g_healthy_last_obs_ms = now_ms;
        } else {
            /* 计数观测须分布（R6）：与上次计数观测间隔至少
             * DEGRADE_RECOVERY_MIN_OBS_INTERVAL_MS 才计数——同 now
             * 重复 tick、窗首毫秒簇集都不是新观测，窗尾单个端点
             * 补不满分布。0.2Hz 首尾两 tick 只有 2 次计数观测，
             * 时长够、密度不够，不恢复。 */
            if (now_ms - g_healthy_last_obs_ms >=
                DEGRADE_RECOVERY_MIN_OBS_INTERVAL_MS) {
                g_healthy_observations++;
                g_healthy_last_obs_ms = now_ms;
            }
            if (now_ms - g_healthy_since_ms >= DEGRADE_RECOVERY_HEALTHY_MS &&
                g_healthy_observations >=
                    DEGRADE_RECOVERY_MIN_OBSERVATIONS) {
                for (int r = 1; r <= DEGRADE_REASON_MAX; r++) {
                    if (g_reason_level[r] >= DEGRADE_L1 &&
                        g_reason_level[r] <= DEGRADE_L2 &&
                        degrade_reason_is_heartbeat_class(r)) {
                        g_reason_level[r] = DEGRADE_L0;
                        g_reason_since_ms[r] = 0;
                    }
                }
                healthy_window_reset_locked();
                recompute_projection();
                return;
            }
        }
    } else {
        healthy_window_reset_locked();
    }

    /* 递进策略（按来源记账，set_level_at 自带同源只升不降） */
    if (lost_count >= 2) {
        /* 多节点失联 → L3。原因取第一个失联节点，不再一律报 planning。 */
        int reason = DEGRADE_REASON_HEARTBEAT;
        for (int i = 0; i < g_supervisor.node_count; i++) {
            const DegradeNodeEntry* e = &g_supervisor.nodes[i];
            int64_t age;
            if (entry_effective_age_locked(e, now_ms, &age) &&
                age > DEGRADE_HB_LOST_MS) {
                reason = reason_for_node(e->name);
                break;
            }
        }
        degrade_set_level_at_locked(DEGRADE_L3, reason, now_ms);
    } else if (lost_count >= 1) {
        int reason = DEGRADE_REASON_NODE_TO;
        for (int i = 0; i < g_supervisor.node_count; i++) {
            const DegradeNodeEntry* e = &g_supervisor.nodes[i];
            int64_t age;
            if (entry_effective_age_locked(e, now_ms, &age) &&
                age > DEGRADE_HB_LOST_MS) {
                reason = reason_for_node(e->name);
                break;
            }
        }
        degrade_set_level_at_locked(DEGRADE_L2, reason, now_ms);
    } else if (timeout_count >= 2) {
        /* 多节点超时确认 → L2，原因取第一个确认超时节点。 */
        int reason = DEGRADE_REASON_NODE_TO;
        for (int i = 0; i < g_supervisor.node_count; i++) {
            const DegradeNodeEntry* e = &g_supervisor.nodes[i];
            if (e->timeout_since_ms != 0 &&
                now_ms - e->timeout_since_ms >= DEGRADE_HB_CONFIRM_MS) {
                reason = reason_for_node(e->name);
                break;
            }
        }
        degrade_set_level_at_locked(DEGRADE_L2, reason, now_ms);
    } else if (timeout_count >= 1) {
        int reason = DEGRADE_REASON_NODE_TO;
        for (int i = 0; i < g_supervisor.node_count; i++) {
            const DegradeNodeEntry* e = &g_supervisor.nodes[i];
            if (e->timeout_since_ms != 0 &&
                now_ms - e->timeout_since_ms >= DEGRADE_HB_CONFIRM_MS) {
                reason = reason_for_node(e->name);
                break;
            }
        }
        degrade_set_level_at_locked(DEGRADE_L1, reason, now_ms);
    }
}

void degrade_supervisor_tick(int64_t now_ms) {
    pthread_mutex_lock(&g_degrade_mutex);
    degrade_supervisor_tick_locked(now_ms);
    pthread_mutex_unlock(&g_degrade_mutex);
    flush_degrade_logs();
}

int64_t degrade_supervisor_declare_tick_period_ms(int64_t period_ms) {
    pthread_mutex_lock(&g_degrade_mutex);
    if (period_ms > 0 && g_tick_period_ms != 0 &&
        g_tick_period_ms != period_ms) {
        /* 单所有者：已有声明时异值重声明拒绝，原声明保留——任意
         * 调用方不许悄悄放宽稀疏门。 */
        int64_t existing = g_tick_period_ms;
        pthread_mutex_unlock(&g_degrade_mutex);
        LOG_WARN("degrade",
                 "tick period redeclare %lldms rejected: %lldms already "
                 "declared (single owner; owner must release first)",
                 (long long)period_ms, (long long)existing);
        return -1;
    }
    if (period_ms <= 0 && g_tick_period_token_claims > 0 &&
        !g_tick_period_legacy_claim) {
        /* 身份锁（R6）：无身份清除清不掉 token 所有者的声明——
         * 被拒的双 monitor cleanup 正是此形态。 */
        int64_t existing = g_tick_period_ms;
        pthread_mutex_unlock(&g_degrade_mutex);
        LOG_WARN("degrade",
                 "tick period clear rejected: %lldms held by token "
                 "owner(s), identity-less clear cannot release it",
                 (long long)existing);
        return -1;
    }
    if (period_ms > 0) {
        g_tick_period_ms = period_ms;
        g_tick_period_legacy_claim = true;
    } else {
        g_tick_period_legacy_claim = false;
        if (g_tick_period_token_claims == 0) g_tick_period_ms = 0;
    }
    int64_t gate = tick_max_gap_locked();
    pthread_mutex_unlock(&g_degrade_mutex);
    return gate;
}

uint64_t degrade_supervisor_claim_tick_period_ms(int64_t period_ms,
                                                 int64_t* gate_out) {
    if (period_ms <= 0) return 0;
    pthread_mutex_lock(&g_degrade_mutex);
    if ((g_tick_period_ms != 0 && g_tick_period_ms != period_ms) ||
        g_tick_period_token_claims >=
            (int)(sizeof(g_tick_period_tokens) /
                  sizeof(g_tick_period_tokens[0]))) {
        int64_t existing = g_tick_period_ms;
        pthread_mutex_unlock(&g_degrade_mutex);
        LOG_WARN("degrade",
                 "tick period claim %lldms rejected: %lldms already "
                 "declared (single owner)",
                 (long long)period_ms, (long long)existing);
        return 0;
    }
    uint64_t token = g_tick_period_next_token++;
    if (token == 0) token = g_tick_period_next_token++;
    g_tick_period_tokens[g_tick_period_token_claims++] = token;
    g_tick_period_ms = period_ms;
    if (gate_out) *gate_out = tick_max_gap_locked();
    pthread_mutex_unlock(&g_degrade_mutex);
    return token;
}

bool degrade_supervisor_release_tick_period_ms(uint64_t owner_token) {
    if (owner_token == 0) return false;
    pthread_mutex_lock(&g_degrade_mutex);
    for (int i = 0; i < g_tick_period_token_claims; i++) {
        if (g_tick_period_tokens[i] != owner_token) continue;
        g_tick_period_tokens[i] =
            g_tick_period_tokens[--g_tick_period_token_claims];
        if (g_tick_period_token_claims == 0 &&
            !g_tick_period_legacy_claim)
            g_tick_period_ms = 0;
        pthread_mutex_unlock(&g_degrade_mutex);
        return true;
    }
    pthread_mutex_unlock(&g_degrade_mutex);
    return false;
}

/* 已持锁。找条目，不存在返回 NULL。 */
static DegradeNodeEntry* find_entry_locked(const char* node_name) {
    for (int i = 0; i < g_supervisor.node_count; i++)
        if (strcmp(g_supervisor.nodes[i].name, node_name) == 0)
            return &g_supervisor.nodes[i];
    return NULL;
}

/* 已持锁。确保条目存在（满表返回 NULL 并出声）；首次转为期望时
 * 记登记时刻，后续份额不重置（不许靠重登记续宽限）。 */
static DegradeNodeEntry* ensure_expected_entry_locked(const char* node_name,
                                                      int64_t now_ms) {
    DegradeNodeEntry* e = find_entry_locked(node_name);
    if (!e) {
        if (g_supervisor.node_count >= DEGRADE_MAX_NODES) {
            LOG_ERROR("degrade",
                      "expect_node '%s' rejected: supervisor table full "
                      "(%d) — this expected node will NOT be watched",
                      node_name, DEGRADE_MAX_NODES);
            return NULL;
        }
        e = &g_supervisor.nodes[g_supervisor.node_count++];
        memset(e, 0, sizeof(*e));
        snprintf(e->name, sizeof(e->name), "%s", node_name);
    }
    if (!e->expected) {
        e->expected = true;
        e->expected_since_ms = now_ms;
        if (!e->seen) e->timeout_since_ms = 0;
    }
    return e;
}

/* 已持锁。一份额撤销后若无份额：去期望标记；未上报整行移除。 */
static void drop_expected_if_unowned_locked(DegradeNodeEntry* e) {
    if (e->expected_legacy || e->expected_token_refs > 0) return;
    e->expected = false;
    e->expected_since_ms = 0;
    if (!e->seen) {
        int idx = (int)(e - g_supervisor.nodes);
        memmove(&g_supervisor.nodes[idx], &g_supervisor.nodes[idx + 1],
                (size_t)(g_supervisor.node_count - idx - 1) *
                    sizeof(DegradeNodeEntry));
        g_supervisor.node_count--;
    }
}

static bool expected_name_valid(const char* node_name, int64_t now_ms) {
    if (!node_name || node_name[0] == '\0' ||
        strlen(node_name) >= DEGRADE_NODE_NAME_LEN) {
        LOG_WARN("degrade", "expect_node rejected: invalid node name");
        return false;
    }
    if (now_ms < 0 || timebase_absurd_future(now_ms)) {
        LOG_WARN("degrade",
                 "expect_node '%s' rejected: registration time %lldms "
                 "outside timebase (grace would be pre-expired/extended)",
                 node_name, (long long)now_ms);
        return false;
    }
    return true;
}

/* 已持锁。登记时刻过去向校验（R8）：守卫参考已建立时，登记时刻
 * 落后参考超过容忍窗说明调用方接错时基/传了陈旧 now——宽限会被
 * 预过期，期望节点首 tick 直接判 L2，与未来向延长宽限是同一病根
 * 的另一半。参考未建立时合成时间轴照常接受（无从判定过去）。 */
static bool expected_time_past_locked(int64_t now_ms) {
    return g_timebase_seen &&
           now_ms < g_timebase_ref_ms - DEGRADE_TIMEBASE_SKEW_MS;
}

static void log_expected_time_past(const char* node_name, int64_t now_ms,
                                   int64_t ref_ms) {
    LOG_WARN("degrade",
             "expect_node '%s' rejected: registration time %lldms is "
             "in the past vs timebase ref %lldms (skew tol %dms) — "
             "grace would be pre-expired",
             node_name, (long long)now_ms, (long long)ref_ms,
             DEGRADE_TIMEBASE_SKEW_MS);
}

bool degrade_supervisor_expect_node(const char* node_name, int64_t now_ms) {
    if (!expected_name_valid(node_name, now_ms)) return false;
    pthread_mutex_lock(&g_degrade_mutex);
    if (expected_time_past_locked(now_ms)) {
        int64_t ref_ms = g_timebase_ref_ms;
        pthread_mutex_unlock(&g_degrade_mutex);
        log_expected_time_past(node_name, now_ms, ref_ms);
        return false;
    }
    DegradeNodeEntry* e = ensure_expected_entry_locked(node_name, now_ms);
    if (e) e->expected_legacy = true;  /* 旧式份额，重复登记幂等 */
    pthread_mutex_unlock(&g_degrade_mutex);
    return e != NULL;
}

uint64_t degrade_supervisor_claim_expected_node(const char* node_name,
                                                int64_t now_ms) {
    if (!expected_name_valid(node_name, now_ms)) return 0;
    pthread_mutex_lock(&g_degrade_mutex);
    if (expected_time_past_locked(now_ms)) {
        int64_t ref_ms = g_timebase_ref_ms;
        pthread_mutex_unlock(&g_degrade_mutex);
        log_expected_time_past(node_name, now_ms, ref_ms);
        return 0;
    }
    int slot = -1;
    for (int i = 0; i < DEGRADE_EXPECTED_MAX_CLAIMS; i++)
        if (g_expected_claims[i].token == 0) { slot = i; break; }
    if (slot < 0) {
        pthread_mutex_unlock(&g_degrade_mutex);
        LOG_ERROR("degrade",
                  "claim_expected_node '%s' rejected: claim registry "
                  "full (%d) — this expected node will NOT be watched",
                  node_name, DEGRADE_EXPECTED_MAX_CLAIMS);
        return 0;
    }
    DegradeNodeEntry* e = ensure_expected_entry_locked(node_name, now_ms);
    if (!e) {
        pthread_mutex_unlock(&g_degrade_mutex);
        return 0;
    }
    uint64_t token = g_expected_next_token++;
    if (g_expected_next_token == 0) g_expected_next_token = 1;
    g_expected_claims[slot].token = token;
    snprintf(g_expected_claims[slot].name,
             sizeof(g_expected_claims[slot].name), "%s", node_name);
    e->expected_token_refs++;
    pthread_mutex_unlock(&g_degrade_mutex);
    return token;
}

bool degrade_supervisor_release_expected_node(const char* node_name,
                                              uint64_t owner_token) {
    if (!node_name || owner_token == 0) return false;
    pthread_mutex_lock(&g_degrade_mutex);
    for (int i = 0; i < DEGRADE_EXPECTED_MAX_CLAIMS; i++) {
        if (g_expected_claims[i].token != owner_token) continue;
        if (strcmp(g_expected_claims[i].name, node_name) != 0) {
            pthread_mutex_unlock(&g_degrade_mutex);
            LOG_WARN("degrade",
                     "release_expected_node '%s' refused: token owns "
                     "'%s', not this node",
                     node_name, g_expected_claims[i].name);
            return false;
        }
        g_expected_claims[i].token = 0;
        g_expected_claims[i].name[0] = '\0';
        DegradeNodeEntry* e = find_entry_locked(node_name);
        if (e && e->expected_token_refs > 0) {
            e->expected_token_refs--;
            drop_expected_if_unowned_locked(e);
        }
        pthread_mutex_unlock(&g_degrade_mutex);
        return true;
    }
    pthread_mutex_unlock(&g_degrade_mutex);
    return false;  /* 未知/已释放 token 不动现有登记 */
}

bool degrade_supervisor_unexpect_node(const char* node_name) {
    if (!node_name) return false;
    pthread_mutex_lock(&g_degrade_mutex);
    DegradeNodeEntry* e = find_entry_locked(node_name);
    if (!e || !e->expected_legacy) {
        /* 无身份撤销只清旧式份额（R7）：token 所有者的登记摘不掉，
         * 双 monitor cleanup 不许整表摘除在跑一方的期望表。 */
        bool token_owned = e && e->expected_token_refs > 0;
        pthread_mutex_unlock(&g_degrade_mutex);
        if (token_owned)
            LOG_WARN("degrade",
                     "unexpect_node '%s' refused: registration is "
                     "token-owned; owner must release its share",
                     node_name);
        return false;
    }
    e->expected_legacy = false;
    drop_expected_if_unowned_locked(e);
    pthread_mutex_unlock(&g_degrade_mutex);
    return true;
}

int64_t degrade_supervisor_declared_tick_period_ms(void) {
    pthread_mutex_lock(&g_degrade_mutex);
    int64_t period = g_tick_period_ms;
    pthread_mutex_unlock(&g_degrade_mutex);
    return period;
}

int degrade_supervisor_summary(char* buf, int buf_size) {
    if (!buf || buf_size <= 0) return -1;

    DegradeState snap;
    degrade_snapshot(&snap);  /* 自洽投影，不直读全局字段 */
    int level  = (int)snap.degrade_level;
    int reason = (int)snap.degrade_reason;

    pthread_mutex_lock(&g_degrade_mutex);
    int expected_missing = 0;
    for (int i = 0; i < g_supervisor.node_count; i++)
        if (g_supervisor.nodes[i].expected &&
            !g_supervisor.nodes[i].seen)
            expected_missing++;
    int pos = snprintf(buf, buf_size,
        "degrade: level=%d reason=%s nodes=%d expected_missing=%d "
        "tick_period=%lldms sparse_gate=%lldms healthy_obs=%d",
        level, degrade_reason_name(reason), g_supervisor.node_count,
        expected_missing,
        (long long)g_tick_period_ms,
        (long long)tick_max_gap_locked(), g_healthy_observations);

    for (int i = 0; i < g_supervisor.node_count && pos < buf_size - 30; i++) {
        pos += snprintf(buf + pos, buf_size - pos,
                        " %s=%lldms",
                        g_supervisor.nodes[i].name,
                        (long long)(g_supervisor.nodes[i].last_heartbeat_ms > 0
                                    ? g_supervisor.nodes[i].last_heartbeat_ms : 0));
    }
    pthread_mutex_unlock(&g_degrade_mutex);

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
        case DEGRADE_REASON_NODE_TO:      return "node_timeout";
        case DEGRADE_REASON_NONE:         return "none";
        default:                          return "unknown";
    }
}

int degrade_supervisor_node_count(void) {
    pthread_mutex_lock(&g_degrade_mutex);
    int n = g_supervisor.node_count;
    pthread_mutex_unlock(&g_degrade_mutex);
    return n;
}

int degrade_supervisor_node_health(DegradeNodeHealth* out, int max, int64_t now_ms) {
    pthread_mutex_lock(&g_degrade_mutex);
    /* 头文件承诺 out 可为 NULL（仅取数量），旧实现直接解引用会崩。 */
    if (!out || max <= 0) {
        int total = g_supervisor.node_count;
        pthread_mutex_unlock(&g_degrade_mutex);
        return total;
    }
    int n = g_supervisor.node_count;
    if (n > max) n = max;
    for (int i = 0; i < n; i++) {
        const DegradeNodeEntry* e = &g_supervisor.nodes[i];
        DegradeNodeHealth* h = &out[i];
        memset(h, 0, sizeof(*h));
        snprintf(h->name, sizeof(h->name), "%s", e->name);
        h->last_heartbeat_ms = e->seen ? e->last_heartbeat_ms : 0;
        h->expected = e->expected;
        h->seen = e->seen;
        if (!e->seen) {
            /* 期望缺席：年龄 = 登记以来时长（宽限含在内，如实上报）。 */
            h->age_ms = now_ms - e->expected_since_ms;
        } else {
            /* 负年龄如实上报（未来心跳），不 clamp 成 0 掩盖时基问题。 */
            h->age_ms = now_ms - e->last_heartbeat_ms;
        }
        /* 与 degrade_supervisor_tick 的确认条件保持一致（同一组阈值宏）。 */
        h->timed_out = (e->timeout_since_ms != 0 &&
                        now_ms - e->timeout_since_ms >= DEGRADE_HB_CONFIRM_MS &&
                        (e->seen || !e->expected ||
                         now_ms > e->expected_since_ms +
                                      DEGRADE_EXPECTED_STARTUP_GRACE_MS));
        int64_t eff_age;
        h->lost = entry_effective_age_locked(e, now_ms, &eff_age) &&
                  eff_age > DEGRADE_HB_LOST_MS;
    }
    pthread_mutex_unlock(&g_degrade_mutex);
    return n;
}
