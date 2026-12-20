#ifndef CLOCK_SERVICE_H
#define CLOCK_SERVICE_H

/**
 * @file clock_service.h
 * @brief 统一时钟服务（纯头文件 + 单 .c 实现）
 *
 * 正常模式：返回 CLOCK_MONOTONIC 单调时间（微秒）。
 * 仿真模式：由外部注入时间戳（bag 回放时使用录制时间）。
 *
 * 用法：
 *   // 获取当前时间（替代各处散落的 clock_gettime）
 *   uint64_t now = clock_now_us();
 *
 *   // 切换到仿真时间（bag 回放）
 *   clock_set_sim_mode(true);
 *   clock_set_sim_time(recorded_timestamp_us);
 *   // ... replay loop ...
 *   clock_set_sim_mode(false);   // 恢复真实时间
 */

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 获取当前时间（微秒）
 * 仿真模式下返回 clock_set_sim_time() 最后设置的值。
 * 正常模式返回 CLOCK_MONOTONIC 单调时间。
 */
uint64_t clock_now_us(void);

/**
 * 获取当前绝对时间（微秒，CLOCK_REALTIME）
 * 不受仿真模式影响，始终返回真实墙钟时间。
 * 用于训练样本时间戳、仪表盘时间戳等需要绝对时间的场景。
 */
uint64_t clock_now_realtime_us(void);

/**
 * 获取墙钟单调时间（微秒，CLOCK_MONOTONIC）
 * 不受仿真模式影响，始终返回真实墙钟单调时间。
 *
 * 用途：测量真实处理延迟。仿真模式下 clock_now_us() 返回按固定步长
 * 推进的逻辑时间（如 50ms/tick），同一 tick 内发布与分发的延迟恒为 0、
 * 跨 tick 才出现 50ms 倍数，使 total_latency_us / p50 / p99 等延迟统计
 * 失去意义。本函数提供不受仿真时钟污染的单调时间源，供 message_bus
 * 等延迟/寿命计算使用。
 */
uint64_t clock_now_monotonic_wall_us(void);

/**
 * 启用/禁用仿真时间模式
 * @param enable  true = 使用仿真时间；false = 使用真实 CLOCK_MONOTONIC
 */
void clock_set_sim_mode(bool enable);

/**
 * 设置仿真时间（仅在 sim_mode=true 时生效）
 * @param timestamp_us  目标时间（微秒，与录制时的 CLOCK_MONOTONIC 对齐）
 */
void clock_set_sim_time(uint64_t timestamp_us);

/**
 * 查询当前是否处于仿真时间模式
 */
bool clock_is_sim_mode(void);

/**
 * 在仿真模式下将逻辑时钟推进 delta_us 微秒。
 * 等价于 clock_set_sim_time(clock_now_us() + delta_us)。
 * 非仿真模式下调用本函数为空操作。
 *
 * 使用方式（仿真主循环）：
 *   clock_set_sim_mode(true);
 *   clock_set_sim_time(0);
 *   while (running) {
 *       // ... 执行一步仿真 ...
 *       clock_advance_us(10000);   // 逻辑时间 +10 ms
 *   }
 */
void clock_advance_us(uint64_t delta_us);

/**
 * 获取仿真步长（微秒）— 由 sim_world_node 初始化时配置。
 * 非仿真模式下返回 0。
 */
uint64_t clock_get_step_us(void);

/**
 * 设置仿真步长（微秒），供 sim_world_node 在 init 时调用。
 * @param step_us  每个 tick 推进的逻辑时间（例如 50000 = 50 ms @20 Hz）
 */
void clock_set_step_us(uint64_t step_us);

/* ── v2: 三模式时间语义 + 跨进程共享内存虚拟时钟 ─────────────────── */

typedef enum {
    CLOCK_MODE_SOFT_RT   = 0,  /* 跟随墙钟（加速比 <= 1），可测实时性 */
    CLOCK_MODE_FAST_TIME = 1,  /* 加速模式（10~100x），响应延迟不具实时有效性 */
    CLOCK_MODE_LOCK_STEP = 2,  /* 锁步模式：最高确定性，抹平实时性 */
} ClockMode;

/** 设置/查询当前时钟模式（与 clock_set_sim_mode 保持兼容）。 */
void clock_set_mode(ClockMode mode);
ClockMode clock_get_mode(void);
const char* clock_mode_name(ClockMode mode);

/**
 * 仅在 CLOCK_MODE_SOFT_RT 下返回 true。
 * 在 FAST_TIME / LOCK_STEP 下返回 false，防止将仿真响应延迟误用于实时性论证。
 */
bool clock_rt_latency_valid(void);

/** 查询当前仿真 tick 序号（每次 clock_advance_us 递增 1）。 */
uint64_t clock_get_tick_seq(void);

/** 设置/查询统一仿真随机种子（跨进程共享）。 */
void clock_set_seed(uint64_t seed);
uint64_t clock_get_seed(void);

/**
 * 挂载/创建跨进程共享内存虚拟时钟页（POSIX shm）。
 * @param shm_name  共享内存名称（如 "/flowengine_clock_1234"）
 * @param create    true=launcher 创建并初始化；false=子节点只读/读写挂载
 * @return 0 成功，-1 失败
 */
int clock_attach_shm(const char* shm_name, bool create);

/** 若环境变量 FLOW_CLOCK_SHM 非空，则自动挂载（create=false）。 */
int clock_attach_env_shm(void);

/** 解除共享内存虚拟时钟挂载（若本进程 create，则同时 shm_unlink）。 */
void clock_detach_shm(void);

/* ── Lock-step 步进同步屏障（单进程线程 / 跨进程 shm 共用） ────────
 *
 * Fail-closed 契约（2026-12-20 假同步修复）：
 *  - 协调器 clock_barrier_step_all 超时/参与方不全时**不推进**逻辑时钟，
 *    返回 -1 并记录 failed_tick；调用方必须停滞重试或显式失败，
 *    不许照常发布下一帧。
 *  - 节点 clock_lockstep_sync 等待超时不再静默返回：停滞上报
 *    （stderr 节流日志），超过 FLOW_LOCKSTEP_STALL_CAP_MS（缺省 30s）
 *    返回 false，调用方必须显式失败（退出循环/进程），不许照跑。
 *  - 参与方必须先注册、退出时注销；协调器按 expected 人数核对
 *    active+left，未到齐不推进。注册只占槽不算就绪：必须完成一次
 *    done_tick(当前 tick) 才算该 tick 就绪（首 tick 也不例外）。
 *  - tick 预算到达后协调器置 held：节点等待不计入停滞上限，
 *    仿真冻结在预算 tick，不再推进也不误报超时。
 */
#define CLOCK_BARRIER_MAX_SLOTS 32

/** 注册一个 lock-step 参与方，返回槽位 [0..31]；槽位已满返回 -1。 */
int clock_barrier_register(void);

/** 注销参与方：槽位转 left，协调器不再等它；槽位可被新参与方复用。 */
void clock_barrier_unregister(int slot_id);

/** 标记 slot_id 已完成 tick_seq 的计算。 */
void clock_barrier_done_tick(int slot_id, uint64_t tick_seq);

/** 等待 tick_seq 推进到 >= expected_tick（超时返回 false）。 */
bool clock_barrier_wait_tick(uint64_t expected_tick, uint32_t timeout_ms);

/**
 * 协调器等待所有已注册参与方完成当前 tick，再推进 delta_us。
 * 成功返回就绪方数量（>=0）；超时/参与方不全/无人参与返回 -1 且
 * **不推进**时钟（fail-closed）。timeout_ms=0 表示无限等待。
 */
int clock_barrier_step_all(uint64_t delta_us, uint32_t timeout_ms);

/** 声明期望参与方总数（launcher 按 pipeline 核对后设置）；0=未声明。 */
void clock_barrier_set_expected(uint32_t expected);
uint32_t clock_barrier_get_expected(void);

/** 屏障计数快照（停滞上报用）：active/left/ready/expected，NULL 跳过。 */
void clock_barrier_counts(uint32_t* active, uint32_t* left,
                          uint32_t* ready, uint32_t* expected);

/** 最近一次 step_all 失败的 tick；无失败返回 UINT64_MAX。 */
uint64_t clock_barrier_failed_tick(void);

/** tick 预算冻结：held=true 时节点等待不计停滞上限。 */
void clock_barrier_set_held(bool held);
bool clock_barrier_is_held(void);

/** 节点侧 Lock-Step 轻量封装：仅在 CLOCK_MODE_LOCK_STEP 下注册与同步。 */
typedef struct {
    int      slot;
    uint64_t tick;
} ClockLockstepSlot;

/**
 * 初始化节点 lock-step 槽位。非 lock-step 模式恒 true；
 * lock-step 下注册失败返回 false（显式失败，不许无同步照跑）。
 */
bool clock_lockstep_init(ClockLockstepSlot* s);

/** 注销槽位（节点退出时调用；非 lock-step 为空操作）。 */
void clock_lockstep_deinit(ClockLockstepSlot* s);

/**
 * 完成当前 tick 并等待下一 tick 释放。timeout_ms 为单次等待/上报
 * 间隔；总停滞超过 FLOW_LOCKSTEP_STALL_CAP_MS（缺省 30000）返回
 * false。非 lock-step 模式恒 true；lock-step 下无槽位返回 false。
 */
bool clock_lockstep_sync(ClockLockstepSlot* s, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* CLOCK_SERVICE_H */
