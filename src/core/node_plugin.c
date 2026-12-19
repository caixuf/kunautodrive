/**
 * @file node_plugin.c
 * @brief NodePlugin 托管模式（managed mode）运行时支持
 *
 * node_start_managed() 需要跨编译单元调用调度器 + TaskBase 运行时，
 * 故单独在此实现并链入 libflowengine_core。
 *
 * node_announce_self() 也从之前的 static inline 迁移至此，
 * 避免头文件内联函数需要 include transport.h 造成污染。
 */

#include "node_plugin.h"
#include "task_interface.h"
#include "scheduler.h"
#include "task_lifecycle_internal.h"
#include "error_codes.h"
#include "transport.h"
#include "logger.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int node_plugin_validate(const NodePlugin* plugin, char* err, size_t err_size) {
    if (err && err_size > 0) err[0] = '\0';
    if (!plugin) {
        if (err) snprintf(err, err_size, "node_get_plugin() returned NULL");
        return -1;
    }
    if (plugin->api_version != 0 &&
        plugin->api_version != NODE_PLUGIN_API_VERSION) {
        if (err) snprintf(err, err_size,
                          "incompatible plugin ABI version %u (expected %u)",
                          plugin->api_version, NODE_PLUGIN_API_VERSION);
        return -1;
    }
    /* 宿主生命周期必调用的四个钩子缺一不可：此前两模式都不查就直接
     * 调用，缺钩子的插件在启动/关停路径上直接段错误，且退出码与
     * 「节点正常崩溃」不可区分。health 是可选钩子，不在此列。 */
    if (!plugin->init || !plugin->start || !plugin->stop || !plugin->cleanup) {
        if (err) snprintf(err, err_size,
                          "plugin missing lifecycle hook(s):%s%s%s%s",
                          plugin->init    ? "" : " init",
                          plugin->start   ? "" : " start",
                          plugin->stop    ? "" : " stop",
                          plugin->cleanup ? "" : " cleanup");
        return -1;
    }
    return plugin->api_version == 0 ? 1 : 0;
}

void node_announce_self(Transport* transport, const NodePlugin* plugin) {
    if (!transport || !plugin || !plugin->name) return;
    char json[1024];
    int n = snprintf(json, sizeof(json),
        "{\"name\":\"%s\",\"version\":\"%s\",\"description\":\"%s\",\"pid\":%d,\"alive\":true,\"topics\":[",
        plugin->name,
        plugin->version     ? plugin->version     : "1.0.0",
        plugin->description ? plugin->description : "",
        (int)getpid());
    int need_comma = 0;
    if (plugin->input_topics) {
        for (int i = 0; plugin->input_topics[i] && n < (int)sizeof(json)-60; i++) {
            n += snprintf(json+n, sizeof(json)-n,
                         "%s{\"topic\":\"%s\",\"role\":\"sub\",\"caps\":2}",
                         need_comma ? "," : "", plugin->input_topics[i]);
            need_comma = 1;
        }
    }
    if (plugin->output_topics) {
        for (int i = 0; plugin->output_topics[i] && n < (int)sizeof(json)-60; i++) {
            n += snprintf(json+n, sizeof(json)-n,
                         "%s{\"topic\":\"%s\",\"role\":\"pub\",\"caps\":1}",
                         need_comma ? "," : "", plugin->output_topics[i]);
            need_comma = 1;
        }
    }
    n += snprintf(json+n, sizeof(json)-n, "]}");
    transport_publish(transport, "flowengine/node_info", json, (uint32_t)n + 1);
}

int node_start_managed(NodePlugin* plugin, Scheduler* sched) {
    if (!plugin || !sched) {
        return -1;
    }

    /* 仅当前 ABI 插件且显式设置了 taskbase 才走托管路径。旧版
     * 插件嵌入的 TaskBase 布局更小，解引用新字段即越界：显式
     * 拒绝，旧插件继续使用自管的 start() 线程路径。 */
    if (plugin->api_version != NODE_PLUGIN_API_VERSION || !plugin->taskbase) {
        LOG_WARN("node_plugin",
                 "%s: managed mode requires api_version==%u and plugin->taskbase set (got %u)",
                 plugin->name ? plugin->name : "?", NODE_PLUGIN_API_VERSION,
                 plugin->api_version);
        return ERR_INVALID_PARAM;
    }
    if (!task_abi_valid(plugin->taskbase)) {
        LOG_WARN("node_plugin",
                 "%s: taskbase magic/ABI handshake failed, refusing managed start",
                 plugin->name ? plugin->name : "?");
        return ERR_INVALID_PARAM;
    }

    /* 1) 注册到调度器（OBSERVE：execute 由自有线程跑，调度器只
     *    做 choreo 唤醒/统计，worker 永不派发，杜绝双驱动）。 */
    int tid = scheduler_register_task_ex(sched, plugin->taskbase, plugin->name,
                                         SCHEDULER_DRIVE_OBSERVE);
    if (tid < 0) {
        LOG_WARN("node_plugin", "%s: scheduler_register_task_ex failed (%d)",
                 plugin->name ? plugin->name : "?", tid);
        return tid;
    }

    /* 2) 派生工作线程：task_start 创建 joinable pthread，在线程内依次调用
     *    vtable->initialize()（若有）、vtable->execute()（节点主循环，应循环
     *    检查 task->should_stop）、vtable->cleanup()（若有）。
     *    scheduler_start() 启动后台监控线程，定期检查任务延迟和健康状态。 */
    int rc = task_start(plugin->taskbase);
    if (rc != 0) {
        LOG_WARN("node_plugin", "%s: task_start failed (%d), rolling back registration",
                 plugin->name ? plugin->name : "?", rc);
        scheduler_unregister_task(sched, tid);
        return rc;
    }

    /* 3) 翻开调度器运行标志（幂等：多个托管节点共享同一调度器，首节点启动） */
    rc = scheduler_start(sched);
    if (rc != 0) {
        LOG_WARN("node_plugin", "%s: scheduler_start failed (%d), rolling back",
                 plugin->name ? plugin->name : "?", rc);
        task_stop(plugin->taskbase);
        scheduler_unregister_task(sched, tid);
        return rc;
    }

    /* 4) 为每个输入 topic 注册 choreo 触发：当消息到达该 topic 时，
     *    scheduler 的 choreo_trigger_callback 唤醒该任务。
     *    C 节点已经在 execute() 中自管轮询，但注册后 scheduler 的
     *    LatencyTracker / RateControl 可监控 topic 数据到达频率。
     *    C++ 节点后续可通过 scheduler_choreo_wait() 替代 select_for()
     *    实现真正的数据驱动调度。 */
    if (plugin->input_topics) {
        for (int t = 0; plugin->input_topics[t]; t++) {
            rc = scheduler_choreo_trigger_on(sched, tid, plugin->input_topics[t]);
            if (rc != 0)
                LOG_WARN("node_plugin", "%s: choreo trigger '%s' failed (%d)",
                         plugin->name ? plugin->name : "?",
                         plugin->input_topics[t], rc);
        }
    }

    return 0;
}

int node_stop_managed(NodePlugin* plugin) {
    if (!plugin || !plugin->taskbase) return 0;
    if (plugin->api_version != NODE_PLUGIN_API_VERSION) return 0;
    if (!task_abi_valid(plugin->taskbase)) return 0;
    int rc = task_stop(plugin->taskbase);
    if (rc != 0) {
        LOG_WARN("node_plugin",
                 "%s: managed task_stop failed (%d), "
                 "attempting destroy anyway",
                 plugin->name ? plugin->name : "?", rc);
    }
    rc = task_base_destroy(plugin->taskbase);
    if (rc != 0) {
        LOG_WARN("node_plugin",
                 "%s: managed task_base_destroy failed (%d); "
                 "scheduler entry may dangle into plugin cleanup",
                 plugin->name ? plugin->name : "?", rc);
        return rc;
    }
    return 0;
}
