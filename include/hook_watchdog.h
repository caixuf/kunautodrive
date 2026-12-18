#ifndef HOOK_WATCHDOG_H
#define HOOK_WATCHDOG_H

/* 钩子看门狗（⑥ R7）：dlopen/node_host 的 init/start/stop/cleanup
 * 与 dlopen/dlsym/node_get_plugin 都是同进程同步调用，插件楔死时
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
    char* end = NULL;
    long v = strtol(env, &end, 10);
    if (!end || *end != '\0' || v < 0 || v > 600) {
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
        fprintf(stderr,
                "[hook-watchdog] node '%s' %s wedged for %ds — "
                "hook did not return, exiting nonzero (124) "
                "instead of hanging; descendant sweep cannot "
                "run from a wedged host\n",
                wd->node, wd->hook, wd->timeout_sec);
        fflush(stderr);
        _exit(124);
    }
    return NULL;
}

/* arm 成功返回 1；禁用/线程创建失败返回 0（失败已点名，调用方
 * 仍执行钩子但无看门狗保护，不静默）。 */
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
                "node '%s' %s — hook runs unguarded\n",
                wd->node, wd->hook);
        pthread_cond_destroy(&wd->cond);
        pthread_mutex_destroy(&wd->mutex);
        return 0;
    }
    wd->started = 1;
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
}
#else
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

#endif /* HOOK_WATCHDOG_H */
