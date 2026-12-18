#ifndef TASK_LIFECYCLE_INTERNAL_H
#define TASK_LIFECYCLE_INTERNAL_H

/**
 * @file task_lifecycle_internal.h
 * @brief 任务生命周期内部 API（② R2：transition API internal 化）
 *
 * 仅供基础设施实现（scheduler / task_manager / node_plugin）使用，
 * 节点/插件代码不得 include 本头：生命周期转移只能经
 * task_start/task_stop/task_restart 与调度器 dispatch lease 发生，
 * 不许外部代码裸调转移绕过 claim/lease/所有权检查。
 */

#include "task_interface.h"

#ifdef __cplusplus
extern "C" {
#endif

/** magic/ABI/struct_size 握手校验。false = 未 init 或旧布局对象。 */
bool task_abi_valid(const TaskBase* task);

/**
 * 请求一次生命周期转移（基础设施用）。
 * 合法转移表见 task_interface.h 文件头契约；非法转移显式返回
 * ERR_ILLEGAL_TRANSITION、状态不变、transition_reject_count+1。
 * SM 投影镜像失败计数后强制对齐 sm.current，不回滚权威状态。
 */
int task_transition_state(TaskBase* task, TaskState new_state);

/** 入账一次 execute 结果：execution_count+1，ret!=0 时 error_count+1。 */
void task_note_execution_result(TaskBase* task, int ret);

/**
 * 驱动所有权 claim（调度器注册时调用）。
 * owner 须为 SCHEDULER_DISPATCH 或 SCHEDULER_OBSERVE；
 * 任务已有任何驱动方（含另一调度器）时 ERR_BUSY 拒绝。
 * R3：DISPATCH claim 额外要求 execute/initialize 不在途且无
 * 未回收自有线程（OBSERVE 运行中注销后转 DISPATCH 在自有
 * 线程结束前一律 ERR_BUSY，永不双 execute 并发）；destroy
 * 在途同样 ERR_BUSY。成功后 drive_owner_ref/entry_id 记录
 * 注册方，供注销/destroy 回收。
 */
int task_drive_claim(TaskBase* task, TaskDriveOwner owner,
                     void* scheduler_ref, int entry_id);

/**
 * 释放调度器驱动所有权（注销/调度器销毁时）；ref 不匹配不释放。
 * R3：DISPATCH 任务 execute/initialize 在途时显式 ERR_BUSY 且
 * 所有权不变（调用方须先停稳/等 lease 释放再注销）；OBSERVE
 * 运行中释放只摘 choreo/统计，自有线程 execute 记账仍挡住
 * 后续 DISPATCH claim。
 * @return 0 已释放（或本无匹配所有权）；ERR_BUSY execute 在途
 */
int task_drive_release(TaskBase* task, void* scheduler_ref);

/** execute/initialize 是否在途（统一 lease 记账，注销前预检）。 */
bool task_execute_busy(TaskBase* task);

/**
 * Dispatch lease claim：调度器 worker 派发 execute 前必须持有。
 * 在 lifecycle_mutex 下原子完成：magic/所有权（须 DISPATCH 且
 * ref 匹配）/状态（INITIALIZED/RUNNING）/should_stop/in-flight
 * 检查，INITIALIZED 原子 claim 到 RUNNING，in-flight 租约+1。
 * 与 task_stop 二选一：claim 先行则 stop 等租约释放；stop 先行
 * （STOPPING/终态）则 claim 显式拒绝、execute 永不被调用。
 * @return 0 持有租约；ERR_BUSY 已有租约/所有权不符；
 *         ERR_ILLEGAL_TRANSITION 状态不可派发
 */
int task_dispatch_claim(TaskBase* task, void* scheduler_ref);

/**
 * 确保本生命周期 initialize 已成功（持 lease 时调用）。
 * 首次调用在 lifecycle 锁外跑 vtable->initialize（重入生命
 * 周期 API 显式 ERR_BUSY）；失败落 ERROR、计数、不调
 * cleanup，返回错误，调用方不得再 execute。
 */
int task_ensure_initialized(TaskBase* task);

/**
 * Dispatch lease release：入账 execute 结果并落点。
 * ret!=0 -> ERROR（含 STOPPING 期间，不被 STOPPED 掩盖）；
 * ret==0 且 STOPPING -> STOPPED；落终态前调 cleanup（若
 * initialize 成功过）。租约-1 并广播等 stop 的线程。
 * ran_execute=false 表示 claim 后未真正 execute（如 initialize
 * 失败已落 ERROR），只释放租约不重复入账/落点。
 */
void task_dispatch_release(TaskBase* task, int exec_ret, bool ran_execute);

/**
 * 终态复位：STOPPED/ERROR -> INITIALIZED，清 should_stop 与
 * initialize_done，供 task_restart 与调度器驱动任务复活。
 * 非终态显式 ERR_ILLEGAL_TRANSITION。
 */
int task_lifecycle_reset(TaskBase* task);

#ifdef __cplusplus
}
#endif

#endif /* TASK_LIFECYCLE_INTERNAL_H */
