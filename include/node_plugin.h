#ifndef NODE_PLUGIN_H
#define NODE_PLUGIN_H

/**
 * @file node_plugin.h
 * @brief FlowEngine 节点插件接口 — dlopen 动态加载标准
 *
 * 每个节点编译为独立 .so，通过此接口与 flow_launcher 对接。
 * 节点内部不再使用 g_transport / g_bus 等全局变量，
 * 所有基础设施通过 init() 注入。
 *
 * 节点 .so 必须导出的符号:
 *   NodePlugin* node_get_plugin(void);
 *
 * 典型用法 (launcher):
 *   void* lib = dlopen("libfusion_node.so", RTLD_NOW|RTLD_LOCAL);
 *   NodePlugin* (*get)(void) = dlsym(lib, "node_get_plugin");
 *   NodePlugin* p = get();
 *   p->init(bus, transport, discovery, scheduler, params_json);
 *   p->start();
 *   // ... later:
 *   p->stop();
 *   p->cleanup();
 *   dlclose(lib);
 *
 * 对比旧方式 (e2e_demo.c --role，已移除):
 *   旧: ROLE_MATCH("fusion") → 所有节点代码共享一个进程/文件
 *   新: dlopen("libfusion_node.so") → 节点完全独立，改算法不重编译主程序
 *
 * 头文件设计原则：
 *   - 仅前向声明基础设施类型（MessageBus / Transport / DiscoveryManager /
 *     Scheduler / TaskBase），不 include 完整头文件，避免 31 个节点插件
 *     被间接拉入 message_bus.h / transport.h / discovery.h / scheduler.h 的
 *     全部符号。
 *   - 节点插件如需使用这些类型的 API，应在自己的 .c/.cpp 中显式 include。
 */

#include <stddef.h>
#include <stdint.h>
#include "task_interface.h"  /* TaskConfig/TaskBase needed by all managed nodes */
#include "transport.h"       /* transport_publish/subscribe/advertise — every node needs these */
#include "discovery.h"       /* discovery_advertise, CAP_SUBSCRIBER/PUBLISHER */

#ifdef __cplusplus
extern "C" {
#endif

/* ── 前向声明（替代完整 include） ─────────────────────────────── */

typedef struct MessageBus        MessageBus;
typedef struct Transport         Transport;
typedef struct DiscoveryManager  DiscoveryManager;
typedef struct Scheduler         Scheduler;
typedef struct TaskBase          TaskBase;

/**
 * 节点插件 ABI 版本。
 *
 * flow_launcher 加载 .so 后会检查 NodePlugin::api_version：
 *   - 等于本值        → 兼容，正常加载
 *   - 为 0            → 旧插件（未声明版本），告警但允许加载（向后兼容）
 *   - 其它非 0 值     → 不兼容，拒绝加载
 *
 * 每次 NodePlugin 结构体布局或生命周期契约发生不兼容变更时，递增此宏。
 *
 * v2: 在结构体末尾追加 `TaskBase* taskbase` 字段，启用"托管模式"
 * （node_start_managed）。
 * v3 (current, 2026-12-18 ② R2): TaskBase 尾部追加 magic/ABI 握手、
 * 驱动所有权与 dispatch lease 字段，布局与 v2 不兼容。v2 插件
 * 嵌入的 TaskBase 尺寸更小，宿主解引用新字段即越界，故 launcher
 * 拒绝 api_version==2（须按新头文件重编）；api_version==0 的
 * 旧插件仍可加载自管线程，但其 taskbase 永不被宿主解引用，
 * node_start_managed 对非当前版一律显式拒绝。TaskBase 本身另有
 * magic/abi_version/struct_size 握手（TASK_BASE_ABI_VERSION）。
 * v4 (current, 2026-12-18 ② R3): TaskBase 尾部追加 destroy/
 * initialize claim 字段，布局与 v3 不兼容，launcher 拒绝
 * api_version==3（须按新头文件重编）；其余口径同 v3。
 */
#define NODE_PLUGIN_API_VERSION 4u

/* ── 节点插件描述符 ──────────────────────────────────────────── */

typedef struct NodePlugin {
    /* ── ABI 版本（必须首字段，供 launcher 校验） ── */
    uint32_t     api_version;    /**< 置为 NODE_PLUGIN_API_VERSION */

    /* ── 元数据 ─────────────────────────────── */
    const char*  name;           /**< 节点名 (如 "fusion") */
    const char*  version;        /**< 版本号 */
    const char*  description;    /**< 一句话描述 */
    const char** input_topics;   /**< 订阅的 topics, NULL 结尾 */
    const char** output_topics;  /**< 发布的 topics, NULL 结尾 */

    /* ── 生命周期钩子 ─────────────────────────
     * 宿主 progression（launcher 状态机强制，⑥ R6）：
     *   init 成功 → start → stop → cleanup → dlclose
     * 契约定案：
     *   - init() 返回非 0：宿主不调 cleanup（资源状态未知），
     *     直接 dlclose；init 失败路径须自清已分配资源。
     *   - start() 返回非 0：宿主仍调 stop()+cleanup()（可能已
     *     部分启动线程），stop 必须容忍 start 未完全成功。
     *   - stop() 须幂等且限时返回；cleanup() 只调一次，须等待
     *     自有线程退出并回收自派生子进程——派生进程不得
     *     daemonize/脱组长驻，stop/cleanup 后残留后代会被
     *     launcher 按孤儿 TERM→KILL 记账（multi/dlopen 同口径）。
     *   - 钩子同进程同步调用，宿主看门狗计时（⑥ R7）：dlopen/
     *     node_get_plugin/init/start/stop/cleanup 超时未返回
     *     （FLOW_LAUNCHER_HOOK_TIMEOUT_SEC 缺省 30s，0=显式
     *     禁用）宿主点名 node/hook 并以 124 非零退出，不永久
     *     挂死；合法慢钩子须调大超时。Windows 无看门狗。 */

    /**
     * 初始化: 注入基础设施，解析 params_json，注册 topic 订阅/发布。
     * 在 start() 前调用。
     * @return 0 成功, 非 0 失败
     */
    int  (*init)(MessageBus* bus, Transport* transport,
                 DiscoveryManager* discovery, Scheduler* scheduler,
                 const char* params_json);

    /**
     * 启动执行: 创建内部任务线程，进入运行循环。
     * @return 0 成功
     */
    int  (*start)(void);

    /**
     * 请求优雅停止: 设置 should_stop 标志，不阻塞。
     */
    void (*stop)(void);

    /**
     * 等待线程退出 + 释放资源。在 stop() 后调用。
     */
    void (*cleanup)(void);

    /**
     * 健康检查 (可选, NULL = 不检查)
     * @return 0 正常, 非 0 异常
     */
    int  (*health)(void);

    /* ── v2: 托管模式（managed mode）────────────────────────── */

    /**
     * 节点嵌入的 TaskBase（可选, NULL = 自管线程的旧路径）。
     *
     * 节点在 init() 里调用 task_base_init(&g.taskbase, &my_vtable, &cfg)
     * 初始化好嵌入的 TaskBase，并赋值 plugin->taskbase = &g.taskbase，
     * 即可在 start() 中调用 node_start_managed() 享受调度器的全部能力
     * （RateControl / LatencyTracker / ResourceQuota / 统一 should_stop /
     * 反射式状态机）。节点无需再 pthread_create 自建线程。
     *
     * ABI 规则: 此字段为 v2 追加字段。node_start_managed() 仅在
     * api_version==NODE_PLUGIN_API_VERSION 且 taskbase!=NULL 时
     * 解引用；旧插件保持 NULL 并按自管路径运行。
     */
    TaskBase* taskbase;

} NodePlugin;

/* ── 节点 .so 必须导出此函数 ─────────────────────────────────── */
typedef NodePlugin* (*NodeGetPluginFn)(void);
#define NODE_PLUGIN_SYMBOL "node_get_plugin"

/*
 * Windows PE 默认不导出符号（与 ELF .so 不同）。插件入口必须显式 dllexport，
 * 或由 MinGW 链接加 -Wl,--export-all-symbols（见 modules/adas_nodes/CMakeLists.txt）。
 * 新节点定义入口时请加 NODE_PLUGIN_EXPORT，例如：
 *   NODE_PLUGIN_EXPORT NodePlugin* node_get_plugin(void) { return &s_plugin; }
 */
#if defined(_WIN32) || defined(__CYGWIN__)
#  define NODE_PLUGIN_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) && (__GNUC__ >= 4)
#  define NODE_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#  define NODE_PLUGIN_EXPORT
#endif

/* ── 托管模式：让 NodePlugin 自动管理线程 ─────────────────────── */

/**
 * 以"托管模式"启动节点：把 plugin->taskbase 注册到调度器并启动其工作线程。
 *
 * 内部等价于：
 *   scheduler_register_task_ex(sched, plugin->taskbase, plugin->name,
 *                              SCHEDULER_DRIVE_OBSERVE);
 *   task_start(plugin->taskbase);     // 真正派生 pthread 跑 vtable->execute()
 *   scheduler_start(sched);           // 翻开调度器运行标志（幂等）
 *
 * 驱动所有权：托管任务 execute 只由自有线程跑，调度器注册为
 * OBSERVE（choreo 唤醒/统计），worker 永不派发它，杜绝双驱动。
 * 任一步失败回滚注销，不留半注册 entry。
 *
 * 说明：
 *   - scheduler_start() 本身只置位不建线程；真正执行节点主循环的线程来自
 *     task_start()，它派生一个 joinable pthread 调用 taskbase->vtable->execute()
 *     （execute() 应为完整的主循环，循环中检查 task->should_stop 退出）。
 *   - 节点 stop() 应调用 task_stop(plugin->taskbase)（置 should_stop + join），
 *     cleanup() 调用 task_base_destroy(plugin->taskbase)。
 *   - 节点自描述广播 (node_announce_self) 仍由节点在 start() 里调用，因为
 *     transport 指针保存在节点自身。
 *
 * @return 0 成功, 非 0 失败（taskbase 未设置 / 注册失败 / 线程创建失败）
 */
int node_start_managed(NodePlugin* plugin, Scheduler* sched);

/**
 * 托管任务收口：宿主在调用插件 cleanup() 之前调用。
 *
 * task_stop(taskbase) join 工作线程，task_base_destroy(taskbase)
 * 从调度器注销并释放 drive 所有权。部分节点 stop() 只置停止标志、
 * cleanup() 直接 free 嵌入 TaskBase 的上下文且不注销，调度器
 * entry 随即悬垂，scheduler_destroy 的 drive release 读已释放
 * 内存（2026-12-19 合并波 ASAN --multi 实测 9 个节点进程
 * heap-use-after-free，Release 下 inference 关停 SIGSEGV）。
 * 宿主统一收口后，节点 cleanup() 内的重复 task_stop /
 * task_base_destroy 由 ABI magic 守卫幂等拒绝，不双重释放。
 * taskbase 为 NULL / legacy 插件无操作返回 0。
 */
int node_stop_managed(NodePlugin* plugin);

/* ── 插件契约校验（dlopen / node_host 两模式共用一份口径） ────── */

/**
 * 校验 node_get_plugin() 返回的描述符是否可被宿主安全调用。
 *
 * 两启动模式此前各写一份校验且口径不一致（dlopen 查 api_version、
 * node_host 不查；两边都不查函数指针就直接调用）。统一收口到此：
 *   - plugin 为 NULL                          → 拒绝
 *   - api_version 非 0 且 != NODE_PLUGIN_API_VERSION → 拒绝
 *   - init/start/stop/cleanup 任一为 NULL     → 拒绝（宿主必调用）
 *   - api_version == 0（旧插件未声明）        → 放行但返回 1，调用方
 *     必须打 WARN 明示 legacy，不得静默当正常插件
 * name/version/description 为 NULL 不拒绝，调用方打印须空安全。
 *
 * @param plugin  待校验描述符
 * @param err     拒绝原因输出缓冲（可为 NULL）
 * @param err_size err 缓冲大小
 * @return 0 = 合格；1 = legacy 放行（须告警）；-1 = 拒绝（err 有原因）
 */
int node_plugin_validate(const NodePlugin* plugin, char* err, size_t err_size);

/* ── 节点自描述广播 ──────────────────────────────────────────── */

/**
 * 节点在 init() 末尾调用此函数，向 "flowengine/node_info" topic 广播自身元数据。
 *
 * monitor_node 订阅此 topic，收集所有节点信息后写入拓扑 JSON。
 * 这是 dlopen 单进程模式下拓扑感知的标准契约：
 *   - 不依赖共享全局状态（静态库全局变量不跨 dlopen 边界）
 *   - 不依赖 discovery（discovery 只记录远端 peer，不记录本地节点）
 *   - 纯数据驱动：谁启动就广播，monitor 收集即可
 *
 * @param transport  节点 init() 注入的 transport 指针
 * @param plugin     节点自身的 NodePlugin 描述符
 *
 * 实现位于 src/core/node_plugin.c（libflowengine_core.a），
 * 所有节点 .so 链接时自动可用。
 */
void node_announce_self(Transport* transport, const NodePlugin* plugin);

#ifdef __cplusplus
}
#endif

#endif /* NODE_PLUGIN_H */
