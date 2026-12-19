#ifndef HOOK_WATCHDOG_H
#define HOOK_WATCHDOG_H

/* 钩子看门狗（⑥ R7/R8）：dlopen/node_host 的 init/start/stop/cleanup
 * 与 dlopen/dlsym/node_get_plugin/dlclose（析构函数同为插件同步
 * 代码，R8 两席 H1：构造器进看门狗、析构楔死却永久挂）都是
 * 同进程同步调用，插件楔死时
 * 此前宿主永久挂（multi 靠 settle/进程组 SIGKILL 从外部兜底，
 * dlopen 无任何兜底）。看门狗不改变钩子执行线程（仍主线程同步
 * 调用，不引入插件线程亲和/TLS 变化），只在独立线程上计时：
 * 超时未返回即点名 node/hook 并 _exit(124)——楔死线程无法安全
 * 取消/卸载，继续跑只会把挂死伪装成运行中；有界非零退出是
 * fail-closed 口径。代价明说：_exit 不跑关停末扫，插件已派生
 * 的后代可能成孤儿（与 launcher 被 SIGKILL 同形态），故超时
 * 缺省 30s 只兜真楔死，合法慢钩子须调
 * FLOW_LAUNCHER_HOOK_TIMEOUT_SEC（1..600；0=显式禁用并 WARN，
 * 非法值回缺省 30 不静默禁用）。
 * Windows：无看门狗线程实现（未编译验证不硬凑 Win32 代码），
 * 首次 arm 时 WARN 明说边界，钩子楔死仍靠外部杀进程。 */

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#endif

static int hook_watchdog_timeout_sec(void) {
    static int cached = -1;
    if (cached >= 0) return cached;
    cached = 30;
    const char* env = getenv("FLOW_LAUNCHER_HOOK_TIMEOUT_SEC");
    if (!env || !env[0]) return cached;
    /* 严格纯数字（⑥ R8 架构席 G4）：strtol 静默吞前导空白/加号，
     * " 2"/"+2" 生效而 "2 " 判非法，同一带空白形态两种口径。
     * 与注入面同口径：只认 [0-9]+，其余回缺省并点名。 */
    int digits_only = 1;
    for (const char* p = env; *p; p++)
        if (*p < '0' || *p > '9') digits_only = 0;
    char* end = NULL;
    long v = digits_only ? strtol(env, &end, 10) : -1;
    if (!digits_only || !end || *end != '\0' || v < 0 || v > 600) {
        fprintf(stderr,
                "[hook-watchdog] FLOW_LAUNCHER_HOOK_TIMEOUT_SEC='%s' "
                "invalid (want 0..600) — using default 30s\n", env);
        return cached;
    }
    cached = (int)v;
    if (cached == 0)
        fprintf(stderr,
                "[hook-watchdog] FLOW_LAUNCHER_HOOK_TIMEOUT_SEC=0 — "
                "hook watchdog explicitly disabled, wedged hooks "
                "will hang the host\n");
    return cached;
}

#if !defined(_WIN32)
typedef struct {
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int done;
    int started;
    int timeout_sec;
    char node[64];
    char hook[32];
} HookWatchdog;

static void* hook_watchdog_main(void* arg) {
    HookWatchdog* wd = (HookWatchdog*)arg;
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += wd->timeout_sec;
    pthread_mutex_lock(&wd->mutex);
    int rc = 0;
    while (!wd->done && rc == 0)
        rc = pthread_cond_timedwait(&wd->cond, &wd->mutex, &deadline);
    int done = wd->done;
    pthread_mutex_unlock(&wd->mutex);
    if (!done) {
        /* write(2) 直写（⑥ R8 架构席 G3）：楔死钩子可能正持
         * stderr 锁半行输出，fprintf 会让看门狗线程也堵死、
         * 永不 _exit。snprintf 只拼栈缓冲不碰 stdio 锁。 */
        char msg[320];
        int len = snprintf(msg, sizeof(msg),
                "[hook-watchdog] node '%s' %s wedged for %ds — "
                "hook did not return, exiting nonzero (124) "
                "instead of hanging; descendant sweep cannot "
                "run from a wedged host\n",
                wd->node, wd->hook, wd->timeout_sec);
        if (len > 0) {
            if (len >= (int)sizeof(msg)) len = (int)sizeof(msg) - 1;
            ssize_t w = write(2, msg, (size_t)len);
            (void)w;
        }
        _exit(124);
    }
    return NULL;
}

/* arm 失败记账（⑥ R8 两席 G2）：线程创建失败此前只打日志、
 * 钩子无保护照跑且退出码不降级——资源耗尽正是楔死高发形态。
 * 失败置进程级标志，宿主收尾查 hook_watchdog_arm_failed()
 * 进退出码；钩子仍执行（不因看门狗自身失败误杀合法节点），
 * 但不再假装受保护。 */
static int g_hook_watchdog_arm_failed = 0;
static int hook_watchdog_arm_failed(void) {
    return g_hook_watchdog_arm_failed;
}

/* 嵌套深度（⑥ R10 架构席 G4）：R9 嵌套契约只有注释，将来新
 * 调用点在外层 armed 时调 dlclose helper 会原样复活误报/吞预算
 * 且无测试能抓。arm 成功在本线程记深度、disarm 减回，helper
 * 入口深度>0 即点名契约违例并置 arm_failed 同族标志进退出码
 * （机制守卫替代注释契约）。只计成功 arm 的计时器：禁用
 * （timeout=0）/线程创建失败时无外层计时器会误报，不算嵌套，
 * 后者本身已记 arm_failed。同线程调用点是契约面；跨线程
 * dlclose 与外层 armed 并发不在此守卫内（调用点均主线程）。 */
static __thread int g_hook_watchdog_depth = 0;

/* arm 成功返回 1；禁用返回 0；线程创建失败返回 -1 并记账。 */
static int hook_watchdog_arm(HookWatchdog* wd, const char* node,
                             const char* hook) {
    memset(wd, 0, sizeof(*wd));
    wd->timeout_sec = hook_watchdog_timeout_sec();
    if (wd->timeout_sec == 0) return 0;
    snprintf(wd->node, sizeof(wd->node), "%s", node ? node : "?");
    snprintf(wd->hook, sizeof(wd->hook), "%s", hook ? hook : "?");
    pthread_mutex_init(&wd->mutex, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&wd->cond, &attr);
    pthread_condattr_destroy(&attr);
    if (pthread_create(&wd->thread, NULL, hook_watchdog_main, wd) != 0) {
        fprintf(stderr,
                "[hook-watchdog] cannot create watchdog thread for "
                "node '%s' %s — hook runs unguarded, exit will "
                "be nonzero\n",
                wd->node, wd->hook);
        g_hook_watchdog_arm_failed = 1;
        pthread_cond_destroy(&wd->cond);
        pthread_mutex_destroy(&wd->mutex);
        return -1;
    }
    wd->started = 1;
    g_hook_watchdog_depth++;
    return 1;
}

static void hook_watchdog_disarm(HookWatchdog* wd) {
    if (!wd->started) return;
    pthread_mutex_lock(&wd->mutex);
    wd->done = 1;
    pthread_cond_signal(&wd->cond);
    pthread_mutex_unlock(&wd->mutex);
    pthread_join(wd->thread, NULL);
    pthread_cond_destroy(&wd->cond);
    pthread_mutex_destroy(&wd->mutex);
    wd->started = 0;
    if (g_hook_watchdog_depth > 0) g_hook_watchdog_depth--;
}
#else
static int g_hook_watchdog_arm_failed = 0;
static int hook_watchdog_arm_failed(void) {
    return g_hook_watchdog_arm_failed;
}
/* Windows 无看门狗计时器，嵌套深度恒 0（无误报面，见上）。 */
static const int g_hook_watchdog_depth = 0;
typedef struct { int started; } HookWatchdog;
static int hook_watchdog_arm(HookWatchdog* wd, const char* node,
                             const char* hook) {
    (void)node; (void)hook;
    wd->started = 0;
    if (hook_watchdog_timeout_sec() > 0) {
        static int warned = 0;
        if (!warned) {
            warned = 1;
            fprintf(stderr,
                    "[hook-watchdog] no hook watchdog on Windows — "
                    "wedged hooks hang the host until killed "
                    "externally\n");
        }
    }
    return 0;
}
static void hook_watchdog_disarm(HookWatchdog* wd) { (void)wd; }
#endif

/* dlclose 同口径看门狗（⑥ R8 两席 H1）：析构函数是插件同步
 * 代码，与构造器同族；全部 dlclose 调用点（launcher 加载失败/
 * init 失败/收尾，node_host 五处）统一经此 helper，析构楔死
 * 有界 _exit(124) 点名，不在关停末端永久挂。Windows arm 为
 * 无看门狗 WARN 桩，dlclose 本身照常执行，边界明说。
 * 嵌套契约（⑥ R9 两席 G1）：调用方不得在外层看门狗仍 armed
 * 时调本 helper——两计时器同超时、外层先起算必先触发，析构
 * 楔死会被误报成外层 hook 楔死，且 dlclose 预算被加载段已
 * 耗时吃掉（合法慢 dlopen+合法慢 dlclose 各自在预算内也会被
 * 外层总计时杀掉）。加载失败路径须先 disarm 外层再 dlclose，
 * dlclose 独享完整预算与点名。
 * 返回值（⑥ R9 架构席 G2）：rc 非零在此点名（dlerror 取因），
 * 调用方另须把 rc 进 violation/退出码，不得忽略——含加载失败
 * 路径（⑥ R10 架构席 G1：可选节点加载失败走 DEGRADED 退 0，
 * dlclose 同时失败时 .so 仍映射、RTLD_GLOBAL 符号留驻，只点名
 * 不进账则退出码与摘要都看不见）。
 * 嵌套守卫（⑥ R10 架构席 G4）：入口深度>0 点名契约违例并置
 * arm_failed 标志进退出码；dlclose 照常执行（拒绝卸载只会把
 * .so 留映射，不比嵌套计时更安全），违例本身不再静默。 */
static int hook_watchdog_dlclose(const char* node, void* handle) {
    if (!handle) return 0;
    if (g_hook_watchdog_depth > 0) {
        fprintf(stderr,
                "[hook-watchdog] node '%s' dlclose called while an "
                "outer watchdog is armed (depth=%d) — nested "
                "watchdog contract violation, destructor wedge "
                "would be misreported as the outer hook; exit "
                "will be nonzero\n",
                node ? node : "?", g_hook_watchdog_depth);
        g_hook_watchdog_arm_failed = 1;
    }
    HookWatchdog wd;
    hook_watchdog_arm(&wd, node, "dlclose");
    int rc = dlclose(handle);
    hook_watchdog_disarm(&wd);
    if (rc != 0) {
        const char* err = dlerror();
        fprintf(stderr,
                "[hook-watchdog] node '%s' dlclose failed (rc=%d): %s\n",
                node ? node : "?", rc, err ? err : "(unknown)");
    }
    return rc;
}

#endif /* HOOK_WATCHDOG_H */
