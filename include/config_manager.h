#ifndef CONFIG_MANAGER_H
#define CONFIG_MANAGER_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Topic QoS (per-topic)
 */
typedef struct {
    int      depth;              /**< 队列深度 */
    char     policy[16];         /**< "drop_oldest"|"drop_latest"|"block" */
} TopicQosConfig;

/** Topic publish/subscribe declaration */
typedef struct {
    char     topic[64];          /**< Topic name */
    char     type[64];           /**< Message type name */
    char     remap[64];          /**< Remap target (empty = no remap) */
    int      qos_depth;          /**< QoS queue depth (0=default) */
    char     qos_policy[16];     /**< QoS policy */
    char     qos_reliability[16]; /**< "best_effort" or "reliable" */
    int      qos_deadline_ms;    /**< Deadline in ms (0=off) */
    int      qos_lifespan_ms;    /**< Lifespan in ms (0=off) */
} TopicDecl;

/** Resource limits */
typedef struct {
    int      max_memory_mb;      /**< Max memory in MB (0=unlimited) */
    int      max_cpu_percent;    /**< Max CPU % (0=unlimited) */
} ResourceLimits;

/**
 * 调度配置 (per-process)
 */
typedef struct {
    int      priority;           /**< 0=low 1=normal 2=high 3=critical */
    uint64_t cpu_affinity_mask;  /**< CPU 亲和性位掩码 (bit0=core0, 0=不绑定) */
    double   max_frequency_hz;   /**< 最大执行频率 (0=不限制) */
    int      cpuset_start;       /**< CPU 集合起始核心 (for simple range) */
    int      cpuset_end;         /**< CPU 集合结束核心 (-1=不使用范围) */
} SchedulingConfig;

/**
 * 进程配置项
 */
#define PROC_MAX_TOPICS 16
#define PROC_MAX_DEPS    8

typedef struct {
    char name[64];           // 进程名称
    char library_path[256];  // 动态库路径
    char config_data[1024];  // 配置数据
    int priority;            // 优先级 (deprecated, use scheduling.priority)
    bool auto_start;         // 是否自动启动（缺省 true，显式 false 才不启动）
    bool optional;           // 可选节点（缺省 false=必需；显式 true 时启动失败只降级不致命）
    SchedulingConfig scheduling; /**< 调度参数 */
    ResourceLimits    resources;  /**< 资源限制 */
    bool has_scheduling;     // 配置里显式声明了 scheduling（宿主未实现时须明确报错；非对象类型也算声明）
    bool has_resources;      // 配置里显式声明了 resources（同上）
    bool has_priority;       // 配置里显式声明了顶层 priority（哪怕为 0；同上）
    /* 声明计数（截断前真值）：publish/subscribe/depends 数组超上限时
     * 解析只存前 N 个，但 declared 保留配置真值，宿主据此拒绝启动，
     * 不许静默截断（⑥ R2：此前计数被截到上限，超限检查是死代码）。 */
    int publish_declared_count;
    int subscribe_declared_count;
    int depends_declared_count;
    /* 首个字段类型错误（⑥ R2）：⑤ 严格解析后 config_load 当场
     * 失败，此字段不再由解析器写入；保留字段与宿主检查作纵深，
     * 非空时宿主必须拒绝启动。 */
    char parse_error[192];

    /* Publish/Subscribe with remap */
    TopicDecl publish[PROC_MAX_TOPICS];
    int       publish_count;
    TopicDecl subscribe[PROC_MAX_TOPICS];
    int       subscribe_count;

    /* Dependencies */
    char depends[PROC_MAX_DEPS][64];
    int  depends_count;

    /* Per-node params (key=value strings from JSON)。
     * 必须 ≥ NodeDef.params_json[1024]（flow_launcher.c:53），否则超长 params
     * 会在 config_manager.c:193/197 的 snprintf 处被截断，导致 cJSON_Parse
     * 在节点 init() 内失败、节点退回硬编码默认值。原值 256 截断了 sim_world
     * (272B)/traversability(300B)/control(443B) 等节点的 params。 */
    char params[1024];
} ProcessConfig;

/**
 * 调度器全局配置
 */
typedef struct {
    int  mode;               /**< 0=classic 1=choreo */
    int  worker_threads;     /**< 0=auto (hardware_concurrency) */
    int  tick_us;            /**< 调度 tick (默认 1000us) */
} SchedulerGlobalConfig;

/**
 * 启动器配置
 */
typedef struct {
    char log_file[256];      // 日志文件路径
    int log_level;           // 日志级别
    int monitor_interval;    // 监控间隔(秒)
    bool enable_monitor;     // 是否启用监控
    char profile[32];        // default | experimental | hw
    SchedulerGlobalConfig scheduler; /**< 全局调度器配置 */
    ProcessConfig* processes; // 进程配置数组
    int process_count;       // 进程数量
    /* allow_hung_subs: topic 契约 gate 的豁免清单（ci/gates 消费），
     * load/save 往返保留，不再 save 即丢。 */
    char allow_hung_subs[32][64];
    int  allow_hung_subs_count;
} LauncherConfig;

/**
 * 加载配置文件
 * @param config_file 配置文件路径
 * @return 配置结构体指针，失败返回NULL
 */
LauncherConfig* config_load(const char* config_file);

/**
 * params 已知键表只读视图（⑤ R5 漂移门禁）：config_load 的 params
 * 拼写门以此表判定近似拼写。表与存量 config/pipeline*.json 的
 * params 全部键（顶层+嵌套）双向对账由 test_new_modules 钉住：
 * 新键先补表再进 pipeline，删键同步删表。表保持字典序无重复。
 */
int config_params_known_key_count(void);
const char* config_params_known_key_at(int index);  /* 越界返回 NULL */
bool config_params_key_is_known(const char* key);

/**
 * params 顶层键绑节点表只读视图（⑤ R6）：存量 pipeline 实测的
 * 节点→顶层 params 键集。config_load 对表内节点的顶层已知键做
 * 归属校验——单归属键写错节点（control 的 pid_kp 进
 * behavior_planner）或嵌套通用键（kind/topic）写到顶层，失败
 * 点名归属节点，不静默落默认值；多归属通用键（frequency_hz
 * 等）写到表外节点 WARN 放行（存量没写不等于不消费）。
 * 未知新键仍 WARN 放行（节点新消费键不误杀，
 * 补进存量时同步补表）；表外节点只走全局拼写门。表与存量
 * 节点-键对双向对账由 test_new_modules 漂移门禁钉住。
 * node_key_count 对表外节点返回 -1（与表内空集 0 区分）。
 */
int config_params_node_count(void);
const char* config_params_node_at(int index);  /* 越界返回 NULL */
int config_params_node_key_count(const char* node);
const char* config_params_node_key_at(const char* node, int index);
bool config_params_key_belongs_to_node(const char* node, const char* key);

/**
 * 释放配置
 * @param config 配置结构体指针
 */
void config_free(LauncherConfig* config);

/**
 * 保存配置文件
 * @param config 配置结构体指针
 * @param config_file 配置文件路径
 * @return 0成功，非0失败
 */
int config_save(const LauncherConfig* config, const char* config_file);

#ifdef __cplusplus
}
#endif

#endif // CONFIG_MANAGER_H
