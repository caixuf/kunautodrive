/**
 * learner_node.c — 车端增量微调节点 (车端学习闭环 · Stage 3)
 *
 * 订阅 fusion/localization + planning/trajectory（teacher），在车端对已加载的
 * tiny-MLP 进行增量 SGD 微调（在线学习），以资源受限方式低频运行，避免干扰实时
 * 控制链路。定期将更新后的权重保存到磁盘，可通过 model_ota_node 或 modelctl.py
 * 手动 promote 到 C runtime。
 *
 * 设计要点:
 *   1. 在线 SGD: 累积一个滑窗样本缓冲（环形），每次训练步从中随机抽取 mini-batch
 *      执行梯度更新，不阻塞采样/控制链路。
 *   2. 资源受限调度: 采样以 20 Hz 运行（锁存最新特征），训练以 train_hz 运行（默认
 *      0.5 Hz，每 2 秒一次），两者在同一线程中交错，互不干扰。
 *   3. 防灾难性遗忘: 默认 full_finetune=0，只更新顶层 W2/b2；全参数微调需显式开启。
 *   4. 影子保存: 更新后的权重写到 save_path（默认 /tmp/flow_learner_model.txt），
 *      不自动替换 runtime 模型，需 modelctl.py promote 显式提升。
 *   5. 状态上报: 每个训练步发布 learner/status，包含 loss、iteration、buf 利用率等。
 *
 * 数据契约 (与 inference_node/data_recorder 一致):
 *   特征 x[4]  = [ego_v, ego_y, ego_heading, ego_yaw_rate]  (v1, in_dim=4)
 *   特征 x[16] = v1 + front0/1 + control                   (v2, in_dim=16)
 *   标签 y[1]  = planning target_speed                       (模仿 teacher)
 *
 * NodePlugin 接口，编译为 liblearner_node.so。
 */

#include "node_plugin.h"
#include "state_machine.h"
#include "adas_msgs_gen.h"
#include "logger.h"
#include "tiny_mlp.h"
#include "learner_contract.h"

#include "clock_service.h"
#include <cjson/cJSON.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <stdatomic.h>

#define LEARNER_FEAT_DIM     16   /* 最大特征维度 (v2) */
#define LEARNER_BUF_DEFAULT  512  /* 样本环形缓冲默认大小 */
#define LEARNER_BATCH_DEFAULT 32  /* 默认 mini-batch 大小 */

/* ── 单个训练样本 ───────────────────────────────────────────── */

typedef struct {
    float features[LEARNER_FEAT_DIM];
    float label;    /* planning target_speed */
    float reward;   /* 样本权重 [0,1]，高 reward = 好样本 = 更大训练权重 */
} LearnerSample;

/* ── 节点本地状态 ───────────────────────────────────────────── */

static struct {
    Transport*        transport;
    DiscoveryManager* discovery;
    Scheduler*        scheduler;

    /* 托管模式：嵌入 TaskBase，由 node_start_managed 派生线程跑 learner_execute。
     * 取代原先自管的 pthread thread / running / should_stop 三件套。 */
    TaskBase   taskbase;

    ReflectiveStateMachine sm;

    /* 模型 + 互斥（inference 读、train 写，必须加锁） */
    TinyMLP           model;
    pthread_mutex_t   model_mutex;
    char              model_path[256];
    char              save_path[256];

    /* 最新锁存特征（回调写入，train 线程读取） */
    double ego_v, ego_y, ego_heading, ego_yaw_rate;
    double front0_x, front0_y, front0_vx, front0_type, front0_confidence;
    double front1_x, front1_y, front1_vx, front1_type, front1_confidence;
    double ctrl_brake;
    int    ctrl_emergency_stop;
    double planning_target_speed;
    volatile int has_fusion;
    volatile int has_planning;
    volatile int has_obstacles;
    volatile int has_control;
    /* 到达时刻（墙钟 monotonic，⑯ R6）：has_* 只证明到过，新鲜度
     * 由 learner_contract 判；断流后陈旧锁存不再续命训练。 */
    uint64_t fusion_rx_us;
    uint64_t planning_rx_us;
    uint64_t obstacles_rx_us;
    uint64_t control_rx_us;
    uint64_t last_sample_fusion_us;
    uint64_t last_sample_planning_us;
    long stale_rejected;
    long align_rejected;
    long duplicate_skipped;
    uint64_t init_wall_us;  /* health 宽限锚：必填源长期未到/恒 stale 判不健康 */
    uint32_t rng_state;

    /* 样本环形缓冲 */
    LearnerSample*  sample_buf;
    int             buf_size;
    int             buf_head;   /* 下一个写入位置（循环） */
    int             buf_count;  /* 当前有效样本数 */
    pthread_mutex_t buf_mutex;

    /* 配置 */
    double cfg_train_hz;
    int    cfg_batch_size;
    float  cfg_lr;
    int    cfg_full_finetune;
    int    cfg_save_interval;  /* 每 N 步保存一次 */
    int    in_dim_unsupported_warned;

    /* 统计 */
    int   train_step;
    long  rejected_samples;  /* 非有限特征/标签被拒计数（status 可见） */
    float running_loss;   /* EMA 平滑损失 */
    float loss_alpha;     /* EMA 平滑系数 */
} g;

/* 输入锁（⑯ R8 learner 锁落地，评估结论：值得做且便宜）：
 * 回调线程写锁存特征/到达戳/has_*，execute 线程 push_sample 读，
 * health/status 线程读新鲜度——此前全无锁，撕裂读可把新特征配
 * 旧时间戳（或反之）绕过新鲜度/对齐门。静态 mutex 永不销毁，
 * cleanup 后回调/health 仍可安全取锁判 accepting。锁序：
 * input -> buf（push_sample）；do_train_step 的 model -> buf 与
 * input 不嵌套；status 两锁顺序取放不嵌套。回调只在锁内做
 * 字段赋值，解析在锁外。 */
static pthread_mutex_t g_input_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_accepting_inputs;  /* init 成功后置 1，cleanup 先清 */
static int g_learner_initialized;  /* 防未 cleanup 重 init 泄漏/双订阅 */
/* 生命周期锁（⑯ R9）：串行化 init/cleanup 全程。R8 cleanup 先清
 * initialized 再解锁退订/释放，并发 init 可在释放中途 memset g
 * 重建，与 cleanup 的 free/destroy/save 竞态；并发第二次 cleanup
 * 也会见 0 立即返回、调用方可能在释放未完时 dlclose。现 init/
 * cleanup/start/stop 全程持 lifecycle 锁，initialized 在 teardown
 * 全部完成后才清。锁序 lifecycle -> input -> buf；execute/health/
 * 回调不取 lifecycle，不会与 join 死锁。 */
static pthread_mutex_t g_lifecycle_mutex = PTHREAD_MUTEX_INITIALIZER;
/* 运行态（⑯ R10 入口守卫，两席 G1）：只在 lifecycle 锁内读写。
 * 0=未 start，1=运行中，2=已 stop（或 start 失败毒化）。
 * start 只许 initialized 且 0 时进入；1 时幂等返回不重复注册
 * 调度器；2 时显式拒绝（重启须 cleanup+init，taskbase 已
 * join、调度器注册表已有旧条目，原地 restart 无契约）。
 * stop 只在 1 时 task_stop，其余 no-op 不碰 taskbase——旧实现
 * cleanup 后 stop 会锁已 destroy 的 taskbase mutex、init 前
 * stop 锁零初始化 mutex，都是 UB 面。cleanup 后 start 同理
 * 拒绝，不再拿已 free 的 sample_buf/已 destroy 的 mutex 跑。 */
static _Atomic int g_learner_run_state;  /* health 无 lifecycle 锁读（R11） */
/* 本世 init 在 discovery 里新增的 learner/status 条目数
 * （transport_advertise 内部一条 + 本节点显式一条，⑯ R10）：
 * discovery_advertise 只追加不去重，旧实现每 init/cleanup
 * 循环净增两条，终填满 DISC_MAX_TOPICS_PER_NODE。cleanup/
 * 回滚按此计数 discovery_unadvertise 逐条撤销。lifecycle
 * 锁内读写。 */
static int g_disc_internal_added;   /* transport 内部条目真实新增 0/1 */
static int g_disc_explicit_added;   /* 显式条目真实新增 0/1 */
static double g_disc_explicit_freq; /* 显式条目 frequency_hz（撤销匹配键） */
/* 退订失败锁存（⑯ R11 可靠性 G3）：残留回调指向本节点状态，
 * 失败只 WARN 不进账时 health 仍报绿。锁存后 health 恒 -1
 * 直到进程重启——transport_unsubscribe 现仅空参失败、实际
 * 不可达，真失败时宁可显形不假装干净。 */
static _Atomic long g_unsubscribe_failures;
/* save 结果字段 atomic（⑯ R9）：execute 周期保存写、cleanup final
 * save 写、health/status 读，此前只锁了读侧（input 锁）写侧无锁，
 * TSan 必报。放 g 外避免 memset 原子对象；init 时清零。 */
static _Atomic long g_save_failures;
static _Atomic long g_save_durability_failures;
static _Atomic int g_last_save_failed;

/* ── 订阅回调 ────────────────────────────────────────────────── */

/* 有界拷贝再解析（⑯ R6）：消息 data 不保证 NUL 结尾，旧实现直接
 * cJSON_Parse 裸指针越界读。超限/空消息拒绝不置 has_*。 */
#define LEARNER_JSON_MAX 65536u
static cJSON* learner_parse_json_bounded(const Message* msg) {
    if (!msg || msg->data_size == 0 || msg->data_size > LEARNER_JSON_MAX)
        return NULL;
    const uint8_t* data = (const uint8_t*)message_bus_message_data(msg);
    if (!data) return NULL;
    char* copy = (char*)malloc((size_t)msg->data_size + 1);
    if (!copy) return NULL;
    memcpy(copy, data, msg->data_size);
    copy[msg->data_size] = '\0';
    cJSON* root = cJSON_Parse(copy);
    free(copy);
    return root;
}

static void on_fusion(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    /* fusion/localization publishes cJSON. 四字段全必填全量程才采纳
     * 整帧并写到达时刻（⑯ R7 H1 接线）：R6 只写了契约纯函数，
     * on_fusion 仍是旧实现——任一字段置 has_fusion、fusion_rx_us
     * 全仓零赋值，新鲜度门把每个样本恒判 stale、learner 永不训练
     * 而 health 报 0。坏帧/部分帧不刷新到达时刻、不拼陈旧值。 */
    cJSON* root = learner_parse_json_bounded(msg);
    if (!root) return;
    cJSON* jv = cJSON_GetObjectItemCaseSensitive(root, "v");
    cJSON* jy = cJSON_GetObjectItemCaseSensitive(root, "y");
    cJSON* jh = cJSON_GetObjectItemCaseSensitive(root, "heading");
    cJSON* jr = cJSON_GetObjectItemCaseSensitive(root, "yaw_rate");
    int ok = cJSON_IsNumber(jv) && cJSON_IsNumber(jy) &&
             cJSON_IsNumber(jh) && cJSON_IsNumber(jr) &&
             learner_fusion_valid(jv->valuedouble, jy->valuedouble,
                                  jh->valuedouble, jr->valuedouble);
    if (ok) {
        double v = jv->valuedouble, y = jy->valuedouble;
        double h = jh->valuedouble, r = jr->valuedouble;
        pthread_mutex_lock(&g_input_mutex);
        if (g_accepting_inputs) {
            g.ego_v = v;
            g.ego_y = y;
            g.ego_heading = h;
            g.ego_yaw_rate = r;
            g.fusion_rx_us = clock_now_monotonic_wall_us();
            g.has_fusion = 1;
        }
        pthread_mutex_unlock(&g_input_mutex);
    }
    cJSON_Delete(root);
}

static void on_planning(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    /* planning/trajectory 是二进制 Trajectory 序列化，不是 JSON。
     * 用 cJSON_Parse 解析二进制数据会触发 strtod_l 断言崩溃（堆损坏）。
     * 改为 Trajectory_deserialize，与 inference_node / data_recorder_node 一致。 */
    Trajectory traj;
    memset(&traj, 0, sizeof(traj));
    /* valid 位 + point_count 界 + 标签量程全查（⑯ R6）：旧实现
     * invalid 轨迹照样当 teacher 标签训练。 */
    if (Trajectory_deserialize(&traj, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) == 0
        && traj.valid && traj.point_count > 0 && traj.point_count <= 64
        && learner_label_valid((double)traj.points[0].v)) {
        pthread_mutex_lock(&g_input_mutex);
        if (g_accepting_inputs) {
            g.planning_target_speed = (double)traj.points[0].v;
            g.planning_rx_us = clock_now_monotonic_wall_us();
            g.has_planning = 1;
        }
        pthread_mutex_unlock(&g_input_mutex);
    }
}

static void on_obstacles(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    ObstacleList list;
    if (ObstacleList_deserialize(&list, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) != 0)
        return;  /* 解析失败不置 has_obstacles */
    if (list.count > 128) return;  /* 超容量声明是坏帧 */
    /* 扫全表取前两条合法（⑯ R8）：旧实现只看前两条，前两条全坏
     * 时第三条合法障碍被整帧遮蔽。暂存本地，锁内一次落账。 */
    double front[2][5];
    memset(front, 0, sizeof(front));
    int fi = 0;
    for (int i = 0; i < (int)list.count && fi < 2; i++)  /* count<=128 已验 */ {
        if (!learner_obstacle_valid(list.obstacles[i].x,
                                    list.obstacles[i].y,
                                    list.obstacles[i].vx,
                                    list.obstacles[i].confidence))
            continue;  /* 坏障碍不进特征（⑯ R6 量程门） */
        double type_f = 0.0;
        if (list.obstacles[i].type == 3)      type_f = 1.0;
        else if (list.obstacles[i].type == 4)  type_f = 2.0;
        front[fi][0] = list.obstacles[i].x;
        front[fi][1] = list.obstacles[i].y;
        front[fi][2] = list.obstacles[i].vx;
        front[fi][3] = type_f;
        front[fi][4] = list.obstacles[i].confidence;
        fi++;
    }
    if (list.count > 0 && fi == 0) {
        /* 全坏帧不刷新到达时刻、不清旧特征（⑯ R7）：坏帧同时
         * 续命+抹证据是旧病。旧特征由 build_features 陈旧清零。 */
        return;
    }
    pthread_mutex_lock(&g_input_mutex);
    if (g_accepting_inputs) {
        g.front0_x = front[0][0]; g.front0_y = front[0][1];
        g.front0_vx = front[0][2]; g.front0_type = front[0][3];
        g.front0_confidence = front[0][4];
        g.front1_x = front[1][0]; g.front1_y = front[1][1];
        g.front1_vx = front[1][2]; g.front1_type = front[1][3];
        g.front1_confidence = front[1][4];
        g.obstacles_rx_us = clock_now_monotonic_wall_us();
        g.has_obstacles = 1;
    }
    pthread_mutex_unlock(&g_input_mutex);
}

static void on_control_cmd(const Message* msg, void* user_data) {
    (void)user_data;
    if (!msg) return;
    ControlCmd cmd;
    if (ControlCmd_deserialize(&cmd, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) == 0
        && learner_control_valid(cmd.brake)) {
        pthread_mutex_lock(&g_input_mutex);
        if (g_accepting_inputs) {
            g.ctrl_brake = cmd.brake;
            g.ctrl_emergency_stop = cmd.emergency_stop ? 1 : 0;
            g.control_rx_us = clock_now_monotonic_wall_us();
            g.has_control = 1;
        }
        pthread_mutex_unlock(&g_input_mutex);
        return;
    }
    cJSON* root = learner_parse_json_bounded(msg);
    if (!root) return;  /* 解析失败不置 has_control */
    /* JSON 形态须真带合法 brake 才算到场（⑯ R7 收紧 R6）：任意
     * mode 字符串（如 "foo"）曾单独置 has_control、清 emergency
     * 并刷新锁存。mode 只在 brake 合法时作 emergency 辅助判定。 */
    cJSON* j = cJSON_GetObjectItemCaseSensitive(root, "brake");
    int any = 0;
    double brake = 0.0;
    int emergency = 0;
    if (cJSON_IsNumber(j) && learner_control_valid(j->valuedouble)) {
        brake = j->valuedouble;
        any = 1;
        /* emergency 逐帧判定（⑯ R8）：mode 缺席/非字符串即本帧
         * 无 emergency 声明，清零。旧实现只在 mode 在场时更新，
         * 一次 AEB 后生产者改发 brake-only 帧，锁存以新鲜状态
         * 永久为 1 进训练（可靠性席亲核）。 */
        j = cJSON_GetObjectItemCaseSensitive(root, "mode");
        if (cJSON_IsString(j) && j->valuestring)
            emergency = (strstr(j->valuestring, "AEB") ||
                         strstr(j->valuestring, "BRAKE")) ? 1 : 0;
    }
    cJSON_Delete(root);
    if (any) {
        pthread_mutex_lock(&g_input_mutex);
        if (g_accepting_inputs) {
            g.ctrl_brake = brake;
            g.ctrl_emergency_stop = emergency;
            g.control_rx_us = clock_now_monotonic_wall_us();
            g.has_control = 1;
        }
        pthread_mutex_unlock(&g_input_mutex);
    }
}

/* ── 特征构建 ─────────────────────────────────────────────────── */

static void build_features_v2(float feat[LEARNER_FEAT_DIM], uint64_t now_us) {
    /* 可选源陈旧即清零（⑯ R6）：obstacles/control 断流后旧特征
     * 不再锁存续命；清零是显式缺席语义，与无障碍帧同形。 */
    int obstacles_fresh = g.has_obstacles &&
        learner_fresh(now_us, g.obstacles_rx_us, LEARNER_MAX_INPUT_AGE_US);
    int control_fresh = g.has_control &&
        learner_fresh(now_us, g.control_rx_us, LEARNER_MAX_INPUT_AGE_US);
    if (!obstacles_fresh) {
        g.front0_x = g.front0_y = g.front0_vx = 0;
        g.front0_type = g.front0_confidence = 0;
        g.front1_x = g.front1_y = g.front1_vx = 0;
        g.front1_type = g.front1_confidence = 0;
    }
    if (!control_fresh) {
        g.ctrl_brake = 0;
        g.ctrl_emergency_stop = 0;
    }
    feat[0]  = (float)g.ego_v;
    feat[1]  = (float)g.ego_y;
    feat[2]  = (float)g.ego_heading;
    feat[3]  = (float)g.ego_yaw_rate;
    feat[4]  = (float)g.front0_x;
    feat[5]  = (float)g.front0_y;
    feat[6]  = (float)g.front0_vx;
    feat[7]  = (float)g.front0_type;
    feat[8]  = (float)g.front0_confidence;
    feat[9]  = (float)g.front1_x;
    feat[10] = (float)g.front1_y;
    feat[11] = (float)g.front1_vx;
    feat[12] = (float)g.front1_type;
    feat[13] = (float)g.front1_confidence;
    feat[14] = (float)g.ctrl_brake;
    feat[15] = (float)g.ctrl_emergency_stop;
}

/* ── 样本缓冲管理 ──────────────────────────────────────────────── */

/* 调用方不持锁；本函数全程持 input 锁读锁存快照（⑯ R8），
 * buf_mutex 在其内嵌套（锁序 input -> buf）。 */
static void push_sample_locked(void) {
    if (!g_accepting_inputs || !g.has_fusion || !g.has_planning) return;
    uint64_t now_us = clock_now_monotonic_wall_us();
    /* 新鲜度 + 对齐门（⑯ R6 learner 第一刀）：has_* 锁存永不失效
     * 是旧病根——断流后同一帧陈旧特征 20 Hz 复制进缓冲训练。
     * 必填源任一超龄整样本拒绝计数；两源到达偏差过大说明特征
     * 与标签不是同一时刻，同样拒绝。 */
    if (!learner_fresh(now_us, g.fusion_rx_us, LEARNER_MAX_INPUT_AGE_US) ||
        !learner_fresh(now_us, g.planning_rx_us, LEARNER_MAX_INPUT_AGE_US)) {
        g.stale_rejected++;
        return;
    }
    if (!learner_aligned(g.fusion_rx_us, g.planning_rx_us,
                         LEARNER_MAX_ALIGN_SKEW_US)) {
        g.align_rejected++;
        return;
    }
    /* 去重：两必填源都须有新帧才成样本（⑯ R7 收紧 R6）：只要求
     * 任一新帧时 fusion 20Hz + planning 1Hz 会把同一标签复制
     * 约 20 份进缓冲。每样本一份新特征配一份新标签。 */
    if (g.fusion_rx_us == g.last_sample_fusion_us ||
        g.planning_rx_us == g.last_sample_planning_us) {
        g.duplicate_skipped++;
        return;
    }

    LearnerSample s;
    memset(&s, 0, sizeof(s));
    build_features_v2(s.features, now_us);
    s.label = (float)g.planning_target_speed;

    /* 毒样本门：任一特征/标签非有限整样本拒绝并计数。一条 NaN 标签经
     * SGD 把权重打成 NaN 永不恢复（⑯ learner 硬伤）。 */
    if (!isfinite(s.label)) { g.rejected_samples++; return; }
    for (int i = 0; i < LEARNER_FEAT_DIM; i++)
        if (!isfinite(s.features[i])) { g.rejected_samples++; return; }

    /* 样本权重中性 1.0（⑯ R6 reward 冒充收口）：旧实现拿 ego_y
     * 绝对坐标冒充横向误差、brake 冒充 steer 算 instant_reward
     * 给样本加权——没有可信 reward 信号接线前不许伪造权重，
     * 均匀权重是诚实口径。真 reward 源接线后在此恢复。 */
    s.reward = 1.0f;

    g.last_sample_fusion_us = g.fusion_rx_us;
    g.last_sample_planning_us = g.planning_rx_us;
    pthread_mutex_lock(&g.buf_mutex);
    g.sample_buf[g.buf_head] = s;
    g.buf_head = (g.buf_head + 1) % g.buf_size;
    if (g.buf_count < g.buf_size) g.buf_count++;
    pthread_mutex_unlock(&g.buf_mutex);
}

static void push_sample(void) {
    pthread_mutex_lock(&g_input_mutex);
    push_sample_locked();
    pthread_mutex_unlock(&g_input_mutex);
}

/* ── Mini-batch SGD 训练步 ─────────────────────────────────────── */

static float do_train_step(void) {
    pthread_mutex_lock(&g.buf_mutex);
    int available = g.buf_count;
    int buf_size  = g.buf_size;
    int buf_head  = g.buf_head;
    pthread_mutex_unlock(&g.buf_mutex);

    if (available < 2) return -1.0f;  /* 没真训练：调用方不增 step/loss */

    int batch = (g.cfg_batch_size < available) ? g.cfg_batch_size : available;
    float total_loss = 0.0f;

    pthread_mutex_lock(&g.model_mutex);
    if (!g.model.loaded) {
        pthread_mutex_unlock(&g.model_mutex);
        return -1.0f;
    }
    /* label 数组只有 1 元素：out_dim>1 时 SGD 按 out_dim 读栈越界。
     * in_dim 只认 4/16（⑯ R6）：中间维度旧实现截断特征前缀，
     * 语义不对齐还照常训练。 */
    if (!learner_dims_supported(g.model.in_dim, g.model.out_dim)) {
        if (g.in_dim_unsupported_warned < 2) {
            LOG_WARN("learner", "model dims in=%d out=%d 不支持（只认 in=4/16,out=1），车端微调跳过",
                     g.model.in_dim, g.model.out_dim);
            g.in_dim_unsupported_warned = 2;
        }
        pthread_mutex_unlock(&g.model_mutex);
        return -1.0f;
    }

    int in_dim = g.model.in_dim;

    int trained = 0;
    for (int b = 0; b < batch; b++) {
        /* 从环形缓冲随机采样一条 */
        /* xorshift32：rand() 未播种每进程同序列，采样可预测。 */
        g.rng_state ^= g.rng_state << 13;
        g.rng_state ^= g.rng_state >> 17;
        g.rng_state ^= g.rng_state << 5;
        unsigned int ridx = g.rng_state % (unsigned int)available;
        int actual = (buf_head - available + (int)ridx + buf_size * 2) % buf_size;

        pthread_mutex_lock(&g.buf_mutex);
        LearnerSample s = g.sample_buf[actual];
        pthread_mutex_unlock(&g.buf_mutex);

        /* 截断特征到模型 in_dim */
        float feat[TINY_MLP_MAX_IN];
        memset(feat, 0, sizeof(float) * (size_t)in_dim);
        int copy_dim = (in_dim < LEARNER_FEAT_DIM) ? in_dim : LEARNER_FEAT_DIM;
        for (int i = 0; i < copy_dim; i++) feat[i] = s.features[i];

        float label[1] = { s.label };
        /* reward 作为样本权重：高 reward → 学习率不变；低 reward → 学习率衰减
         * 确保最小权重 0.1 防止零梯度导致的遗忘 */
        float sample_lr = g.cfg_lr * fmaxf(s.reward, 0.1f);
        float step_loss = tiny_mlp_sgd_step(&g.model, feat, label,
                                             sample_lr, g.cfg_full_finetune);
        if (step_loss < 0.0f || !isfinite(step_loss)) {
            /* 毒样本/权重已非有限：整步拒绝计数，不进 loss 统计 */
            g.rejected_samples++;
            continue;
        }
        total_loss += step_loss;
        trained++;
    }
    pthread_mutex_unlock(&g.model_mutex);

    if (trained == 0) return -1.0f;
    return total_loss / (float)trained;
}

/* ── 影子模型原子保存（⑯ R6 save_path 面） ─────────────────────── */

/* 保存走 tiny_mlp_save_atomic（同目录临时文件+fsync+rename，
 * 不跟随 save_path 符号链接）。调用方持 model_mutex。 */
static int learner_save_atomic_locked(void) {
    return tiny_mlp_save_atomic(&g.model, g.save_path);
}

/* init 期探 save 目录可写（⑯ R6 eager 口径与 PEM 同族）：目录
 * 缺失/不可写在 init 就失败，不等训练 50 步后 save 才暴露。 */
static int learner_probe_save_dir(void) {
    char dir[256];
    const char* slash = strrchr(g.save_path, '/');
    if (!slash) {
        snprintf(dir, sizeof(dir), ".");
    } else if (slash == g.save_path) {
        snprintf(dir, sizeof(dir), "/");
    } else {
        size_t len = (size_t)(slash - g.save_path);
        if (len >= sizeof(dir)) return -1;
        memcpy(dir, g.save_path, len);
        dir[len] = '\0';
    }
    char tmp_path[320];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s/.learner_probe_XXXXXX",
                 dir) >= (int)sizeof(tmp_path))
        return -1;
    int fd = mkstemp(tmp_path);
    if (fd < 0) return -1;
    close(fd);
    unlink(tmp_path);
    return 0;
}

/* ── 主训练循环（托管模式 execute） ─────────────────────────────── */

static int learner_execute(TaskBase* task) {
    pthread_setname_np(pthread_self(), "learner");

    /* 采样频率 20 Hz，训练频率 cfg_train_hz（通常 0.5~2 Hz） */
    const useconds_t sample_us = 50000u;  /* 50 ms = 20 Hz */
    const double     train_period = g.cfg_train_hz > 0.0
                                    ? 1.0 / g.cfg_train_hz : 2.0;

    double accum = 0.0;
    uint64_t t_last_us = clock_now_us();

    while (!task->should_stop) {
        usleep(sample_us);
        if (task->should_stop) break;

        /* 1. 采样 */
        push_sample();

        /* 2. 检查是否到达训练时刻 */
        uint64_t t_now_us = clock_now_us();
        double dt = (double)(t_now_us - t_last_us) * 1e-6;
        accum += dt;
        t_last_us = t_now_us;
        if (accum < train_period) continue;
        accum = 0.0;

        /* 3. SGD 步：没真训练（无样本/维度不支持/全毒样本）不增 step、
         * 不更新 loss、不触发保存——旧实现照增 step 报 loss 0 假学习。 */
        float loss = do_train_step();
        int trained = (loss >= 0.0f);
        if (trained) {
            g.train_step++;
            /* EMA 平滑损失 */
            if (g.train_step == 1)
                g.running_loss = loss;
            else
                g.running_loss = g.loss_alpha * loss
                               + (1.0f - g.loss_alpha) * g.running_loss;
        }

        /* 4. 周期性保存权重（只在真训练步触发；save 自带有限性门） */
        if (trained && g.cfg_save_interval > 0 &&
            g.train_step % g.cfg_save_interval == 0) {
            pthread_mutex_lock(&g.model_mutex);
            int ret = learner_save_atomic_locked();
            pthread_mutex_unlock(&g.model_mutex);
            atomic_store(&g_last_save_failed, ret == -1);
            if (ret == 0)
                LOG_INFO("learner", "step=%d loss=%.4f → saved %s",
                         g.train_step, g.running_loss, g.save_path);
            else if (ret == -2) {
                /* rename 已提交、目录 fsync 未证耐久：模型已换，
                 * 与未保存分账（⑯ R7），不锁存 health 假失败。 */
                atomic_fetch_add(&g_save_durability_failures, 1);
                LOG_WARN("learner", "step=%d saved but dir fsync unproven: %s",
                         g.train_step, g.save_path);
            } else {
                atomic_fetch_add(&g_save_failures, 1);
                LOG_WARN("learner", "step=%d save failed: %s",
                         g.train_step, g.save_path);
            }
        }

        /* 5. 发布 learner/status */
        {
            pthread_mutex_lock(&g.buf_mutex);
            int buf_cnt = g.buf_count;
            pthread_mutex_unlock(&g.buf_mutex);

            cJSON* s_root = cJSON_CreateObject();
            cJSON_AddNumberToObject(s_root, "step", g.train_step);
            cJSON_AddNumberToObject(s_root, "loss", g.running_loss);
            cJSON_AddNumberToObject(s_root, "lr", g.cfg_lr);
            cJSON_AddNumberToObject(s_root, "buf_count", buf_cnt);
            cJSON_AddNumberToObject(s_root, "buf_size", g.buf_size);
            cJSON_AddNumberToObject(s_root, "full_finetune", g.cfg_full_finetune);
            cJSON_AddNumberToObject(s_root, "model_loaded", g.model.loaded ? 1 : 0);
            cJSON_AddNumberToObject(s_root, "rejected_samples",
                                    (double)g.rejected_samples);
            cJSON_AddNumberToObject(s_root, "stale_rejected",
                                    (double)g.stale_rejected);
            cJSON_AddNumberToObject(s_root, "align_rejected",
                                    (double)g.align_rejected);
            cJSON_AddNumberToObject(s_root, "duplicate_skipped",
                                    (double)g.duplicate_skipped);
            cJSON_AddNumberToObject(s_root, "save_failures",
                                    (double)atomic_load(&g_save_failures));
            cJSON_AddNumberToObject(s_root, "save_durability_failures",
                                    (double)atomic_load(&g_save_durability_failures));
            /* 在学 vs 恒 stale 可区分（⑯ R7 H1）：必填源新鲜度
             * 与样本缓冲同报，health 同口径。 */
            {
                uint64_t now_us = clock_now_monotonic_wall_us();
                pthread_mutex_lock(&g_input_mutex);
                int fusion_fresh = learner_fresh(
                    now_us, g.fusion_rx_us, LEARNER_MAX_INPUT_AGE_US);
                int planning_fresh = learner_fresh(
                    now_us, g.planning_rx_us, LEARNER_MAX_INPUT_AGE_US);
                int emergency = g.ctrl_emergency_stop;
                pthread_mutex_unlock(&g_input_mutex);
                /* emergency 锁存显形（⑯ R8）：此前只进特征不可
                 * 外部观测，AEB 锁存续命无从发现。 */
                cJSON_AddNumberToObject(s_root, "ctrl_emergency_stop",
                                        emergency ? 1 : 0);
                cJSON_AddNumberToObject(s_root, "fusion_fresh",
                                        fusion_fresh ? 1 : 0);
                cJSON_AddNumberToObject(s_root, "planning_fresh",
                                        planning_fresh ? 1 : 0);
            }
            cJSON_AddStringToObject(s_root, "save_path", g.save_path);
            char* s = cJSON_PrintUnformatted(s_root);
            if (s && g.transport)
                transport_publish(g.transport, "learner/status",
                                  (const uint8_t*)s, (uint32_t)strlen(s) + 1);
            free(s);
            cJSON_Delete(s_root);
        }

        if (trained && g.train_step % 20 == 1) {
            pthread_mutex_lock(&g.buf_mutex);
            int buf_cnt = g.buf_count;
            pthread_mutex_unlock(&g.buf_mutex);
            LOG_INFO("learner", "step=%d loss=%.4f lr=%.5f buf=%d/%d %s",
                     g.train_step, (double)g.running_loss, (double)g.cfg_lr,
                     buf_cnt, g.buf_size,
                     g.cfg_full_finetune ? "(full)" : "(top-layer)");
        }
    }

    LOG_INFO("learner", "stopped (step=%d loss=%.4f)", g.train_step, (double)g.running_loss);
    statem_send_event(&g.sm, SM_EVENT_STOP, NULL);
    statem_send_event(&g.sm, SM_EVENT_DONE, NULL);
    return 0;
}

/* 托管模式虚函数表：仅实现 execute()（完整主循环）。initialize/cleanup 由
 * task_thread_fn 在 execute 前后按需调用，这里不需要——节点初始化在
 * NodePlugin.init，资源释放在 NodePlugin.cleanup。 */
static const TaskInterface learner_vtable = {
    .execute = learner_execute,
};

/* ── NodePlugin 实现 ─────────────────────────────────────────── */

static const char* s_inputs[]  = {
    "fusion/localization",
    "planning/trajectory",
    "perception/obstacles",
    "control/cmd",
    NULL
};
static const char* s_outputs[] = {
    "learner/status",
    NULL
};

static NodePlugin s_plugin;

/* 调用方（learner_init wrapper）持 lifecycle+input 锁且已确认未
 * 初始化：memset 清上一世全部锁存（⑯ R8 跨 init 残留：has 标志
 * 与 rx_us、计数/宽限锚同批清零），旧订阅回调在锁外等待后见
 * accepting=0 丢弃，不会把上一世帧写进新一世。本函数只做配置/
 * 分配/模型加载，订阅在 input 锁外进行（⑯ R9，见 wrapper）。 */
static int learner_init_setup_locked(MessageBus* bus, Transport* transport,
                               DiscoveryManager* discovery,
                               Scheduler* scheduler,
                               const char* params_json) {
    (void)bus;
    memset(&g, 0, sizeof(g));
    g.transport   = transport;
    g.discovery   = discovery;
    g.scheduler   = scheduler;

    /* 默认配置 */
    g.cfg_train_hz      = 0.5;
    g.cfg_batch_size    = LEARNER_BATCH_DEFAULT;
    g.cfg_lr            = 0.001f;
    g.cfg_full_finetune = 0;
    g.cfg_save_interval = 50;
    g.buf_size          = LEARNER_BUF_DEFAULT;
    g.loss_alpha        = 0.1f;
    strncpy(g.model_path, "tools/train/model.txt",        sizeof(g.model_path) - 1);
    strncpy(g.save_path,  "/tmp/flow_learner_model.txt",  sizeof(g.save_path)  - 1);

    /* 解析 params_json（⑯ R6 严格化）：解析失败/未知键/类型错/
     * 量程外/路径超长一律 init 失败点名，不再静默回退默认或钳制
     * ——拼写错误曾让 lr/train_hz 静默用默认值训练。 */
    if (!transport || !discovery || !scheduler) {
        LOG_ERROR("learner", "init with null transport/discovery/scheduler");
        return -1;
    }
    if (params_json && params_json[0]) {
        cJSON* p = cJSON_Parse(params_json);
        if (!p || !cJSON_IsObject(p)) {
            LOG_ERROR("learner", "params_json is not a JSON object");
            cJSON_Delete(p);
            return -1;
        }
        static const char* known[] = {
            "train_hz", "lr", "batch_size", "buffer_size",
            "full_finetune", "save_interval", "model_path", "save_path",
        };
        int bad = 0;
        for (cJSON* item = p->child; item && !bad; item = item->next) {
            int found = 0;
            for (size_t k = 0; k < sizeof(known) / sizeof(known[0]); k++)
                if (item->string && strcmp(item->string, known[k]) == 0)
                    found = 1;
            if (!found) {
                LOG_ERROR("learner", "unknown params key: %s",
                          item->string ? item->string : "(null)");
                bad = 1;
                break;
            }
            /* 重复键拒绝（⑯ R7）：cJSON 取首值、后值静默丢弃，
             * 与 ⑤ 参数契约同族。 */
            for (cJSON* prev = p->child; prev != item; prev = prev->next)
                if (prev->string && item->string &&
                    strcmp(prev->string, item->string) == 0) {
                    LOG_ERROR("learner", "duplicate params key: %s",
                              item->string);
                    bad = 1;
                    break;
                }
        }
        cJSON* j;
        j = cJSON_GetObjectItemCaseSensitive(p, "train_hz");
        if (j && !(cJSON_IsNumber(j) &&
                   learner_in_range(j->valuedouble, 0.01, 10.0))) bad = 1;
        else if (j) g.cfg_train_hz = j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(p, "lr");
        if (j && !(cJSON_IsNumber(j) &&
                   learner_in_range(j->valuedouble, 1e-6, 0.1))) bad = 1;
        else if (j) g.cfg_lr = (float)j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(p, "batch_size");
        /* 量程先行再判整数（⑯ R7）：1e30 先 (int) 强转是
         * float-cast-overflow UB，量程内才安全强转。 */
        if (j && !(cJSON_IsNumber(j) &&
                   learner_in_range(j->valuedouble, 1, 4096) &&
                   j->valuedouble == (double)(int)j->valuedouble)) bad = 1;
        else if (j) g.cfg_batch_size = (int)j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(p, "buffer_size");
        /* 量程先行再判整数（⑯ R7）：1e30 先 (int) 强转是
         * float-cast-overflow UB，量程内才安全强转。 */
        if (j && !(cJSON_IsNumber(j) &&
                   learner_in_range(j->valuedouble, 16, 4096) &&
                   j->valuedouble == (double)(int)j->valuedouble)) bad = 1;
        else if (j) g.buf_size = (int)j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(p, "full_finetune");
        if (j && cJSON_IsBool(j)) g.cfg_full_finetune = cJSON_IsTrue(j) ? 1 : 0;
        else if (j && cJSON_IsNumber(j) &&
                 (j->valuedouble == 0.0 || j->valuedouble == 1.0))
            g.cfg_full_finetune = (int)j->valuedouble;
        else if (j) bad = 1;
        j = cJSON_GetObjectItemCaseSensitive(p, "save_interval");
        /* 量程先行再判整数（⑯ R7）：1e30 先 (int) 强转是
         * float-cast-overflow UB，量程内才安全强转。 */
        if (j && !(cJSON_IsNumber(j) &&
                   learner_in_range(j->valuedouble, 0, 100000) &&
                   j->valuedouble == (double)(int)j->valuedouble)) bad = 1;
        else if (j) g.cfg_save_interval = (int)j->valuedouble;
        j = cJSON_GetObjectItemCaseSensitive(p, "model_path");
        if (j && !(cJSON_IsString(j) && j->valuestring && j->valuestring[0] &&
                   strlen(j->valuestring) < sizeof(g.model_path))) bad = 1;
        else if (j) snprintf(g.model_path, sizeof(g.model_path), "%s",
                             j->valuestring);
        j = cJSON_GetObjectItemCaseSensitive(p, "save_path");
        if (j && !(cJSON_IsString(j) && j->valuestring && j->valuestring[0] &&
                   strlen(j->valuestring) < sizeof(g.save_path))) bad = 1;
        else if (j) snprintf(g.save_path, sizeof(g.save_path), "%s",
                             j->valuestring);
        cJSON_Delete(p);
        if (bad) {
            LOG_ERROR("learner", "invalid learner params (see above)");
            return -1;
        }
    }
    if (g.cfg_batch_size > g.buf_size) {
        LOG_ERROR("learner", "batch_size %d > buffer_size %d",
                  g.cfg_batch_size, g.buf_size);
        return -1;
    }
    if (learner_probe_save_dir() != 0) {
        LOG_ERROR("learner", "save_path directory not writable: %s",
                  g.save_path);
        return -1;
    }
    g.init_wall_us = clock_now_monotonic_wall_us();
    g.rng_state = (uint32_t)(clock_now_monotonic_wall_us() ^
                             ((uint64_t)getpid() << 16)) | 1u;

    /* 分配样本缓冲 */
    g.sample_buf = (LearnerSample*)calloc((size_t)g.buf_size, sizeof(LearnerSample));
    if (!g.sample_buf) return -1;

    pthread_mutex_init(&g.buf_mutex,   NULL);
    pthread_mutex_init(&g.model_mutex, NULL);

    /* 加载初始模型 */
    if (tiny_mlp_load(&g.model, g.model_path) == 0) {
        LOG_INFO("learner", "model loaded from %s (in=%d hid=%d out=%d)",
                 g.model_path, g.model.in_dim, g.model.hid_dim, g.model.out_dim);
    } else {
        LOG_WARN("learner", "no model at %s — will wait until model_ota activates one",
                 g.model_path);
    }

    statem_init(&g.sm, NULL, SM_STATE_INITIALIZED, "learner");
    statem_send_event(&g.sm, SM_EVENT_START, NULL);
    return 0;
}

/* 订阅 + TaskBase 初始化（⑯ R9）：调用方持 lifecycle 锁、不持
 * input 锁。R8 全程持 input 锁订阅，到达回调阻塞在锁上，init
 * 释放后以落账时刻写 rx_us，慢 init 时旧帧被当新鲜帧采纳；
 * 且四路 subscribe/advertise 返回值全忽略，订阅全失败 init 仍
 * 成功。现 accepting 仍为 0 时订阅，期间到达的帧被回调丢弃
 * （不冒充新鲜），任一 subscribe/advertise 失败回滚退订+释放
 * 并使 init 失败。discovery_advertise 是拓扑声明面非数据面
 * （共享 DiscoveryManager 满额是常态，⑭ 实测），失败只 WARN。 */
/* 四路退订并查 rc（⑯ R10 可靠性 G3：旧回滚/cleanup 全忽略
 * 退订返回值）。transport_unsubscribe 现仅空参失败，但失败
 * 必须显形——残留回调指向即将释放的状态。返回失败数。 */
static int learner_unsubscribe_all(Transport* transport) {
    static const struct { const char* topic; MessageCallback cb; } subs[] = {
        { "fusion/localization",  on_fusion },
        { "planning/trajectory",  on_planning },
        { "perception/obstacles", on_obstacles },
        { "control/cmd",          on_control_cmd },
    };
    int failures = 0;
    for (size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) {
        if (transport_unsubscribe(transport, subs[i].topic, subs[i].cb) != 0) {
            LOG_ERROR("learner", "unsubscribe %s failed (residual callback latched)",
                      subs[i].topic);
            atomic_fetch_add(&g_unsubscribe_failures, 1);
            failures++;
        }
    }
    return failures;
}

/* 撤销本世新增的 discovery 条目（⑯ R10）：无 transport 层
 * unadvertise API（route 的 is_publisher 残留无害：重复
 * advertise 幂等、publish 仍走原 route），但 discovery
 * 条目只追加不去重，必须逐条撤销防填满。 */
static void learner_unadvertise_discovery(void) {
    if (g.discovery) {
        /* 只撤销本世真实新增（⑯ R11 两席 G1）：满额时新增 0 条
         * 就一条不删，既有 learner/status 声明不被误删；匹配
         * type+freq 且删最后一条，不动更早的既有同名条目。 */
        if (g_disc_explicit_added &&
            discovery_unadvertise_matching(g.discovery, "learner/status",
                                           0x4C524E53u, g_disc_explicit_freq) != 0)
            LOG_WARN("learner", "explicit discovery entry already gone");
        if (g_disc_internal_added &&
            discovery_unadvertise_matching(g.discovery, "learner/status",
                                           0x4C524E53u, 0) != 0)
            LOG_WARN("learner", "internal discovery entry already gone");
    }
    g_disc_internal_added = 0;
    g_disc_explicit_added = 0;
}

static int learner_subscribe_and_task_init(Transport* transport,
                                           DiscoveryManager* discovery) {
    /* advertise 排最后（⑯ R10）：任一 subscribe 失败时 advertise
     * 尚未发生，回滚面只剩退订；旧顺序 advertise 成功后
     * subscribe 失败会残留 discovery 条目且无撤销。 */
    int sub_failures = 0;
    sub_failures += transport_subscribe(transport, "fusion/localization", on_fusion, NULL) != 0;
    sub_failures += transport_subscribe(transport, "planning/trajectory", on_planning, NULL) != 0;
    sub_failures += transport_subscribe(transport, "perception/obstacles", on_obstacles, NULL) != 0;
    sub_failures += transport_subscribe(transport, "control/cmd",          on_control_cmd, NULL) != 0;
    /* transport_advertise 内部 discovery_advertise 忽略返回值
     * （满额新增 0 条仍返 0），真实新增只能靠前后计数差
     * （⑯ R11 两席 G1：旧实现无条件记 1，满额 cleanup 误删
     * 一条既有 learner/status）。discovery 为空时计数 -1，
     * 差值按 0 处理。 */
    int disc_before = discovery_count_advertised(discovery, "learner/status");
    if (sub_failures == 0 &&
        transport_advertise(transport, "learner/status", 0x4C524E53u) != 0)
        sub_failures++;
    int disc_after = discovery_count_advertised(discovery, "learner/status");
    g_disc_internal_added =
        (disc_before >= 0 && disc_after > disc_before) ? 1 : 0;
    if (sub_failures != 0) {
        LOG_ERROR("learner", "subscribe/advertise failed (%d of 5)", sub_failures);
        learner_unsubscribe_all(transport);
        learner_unadvertise_discovery();
        free(g.sample_buf);
        g.sample_buf = NULL;
        pthread_mutex_destroy(&g.buf_mutex);
        pthread_mutex_destroy(&g.model_mutex);
        return -1;
    }
    /* 显式再一条带 train_hz；只有真成功才记账（⑯ R11）。 */
    g_disc_explicit_freq = g.cfg_train_hz;
    if (discovery_advertise(discovery, "learner/status", 0x4C524E53u,
                            CAP_PUBLISHER, g.cfg_train_hz) != 0) {
        LOG_WARN("learner", "discovery_advertise learner/status failed (topology only)");
        g_disc_explicit_added = 0;
    } else {
        g_disc_explicit_added = 1;
    }

    /* 托管模式：初始化嵌入的 TaskBase 并挂上 vtable。s_plugin.taskbase 在
     * 静态初始化里已指向 &g.taskbase，故此处只需填好其内容。max_frequency_hz
     * 取主循环采样频率（usleep 50000us = 20 Hz），与 execute() 内 usleep 周期
     * 一致；cfg_train_hz 是训练子频率，不作为循环速率。 */
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "learner");
    cfg.priority         = TASK_PRIORITY_NORMAL;
    cfg.max_frequency_hz = 1000000.0 / 50000.0;  /* 20 Hz 采样循环 */
    cfg.enable_stats     = true;
    if (task_base_init(&g.taskbase, &learner_vtable, &cfg) != 0) {
        /* 订阅已注册：回滚退订+撤销 discovery+释放，不留悬空
         * 回调与残留拓扑条目（⑯ R8/R10）。 */
        LOG_WARN("learner", "task_base_init failed");
        learner_unsubscribe_all(transport);
        learner_unadvertise_discovery();
        free(g.sample_buf);
        g.sample_buf = NULL;
        pthread_mutex_destroy(&g.buf_mutex);
        pthread_mutex_destroy(&g.model_mutex);
        return -1;
    }

    LOG_INFO("learner",
             "initialized (train=%.2fHz lr=%.5f batch=%d buf=%d %s → %s)",
             g.cfg_train_hz, (double)g.cfg_lr, g.cfg_batch_size, g.buf_size,
             g.cfg_full_finetune ? "full-finetune" : "top-layer-only",
             g.save_path);
    return 0;
}

static int learner_init(MessageBus* bus, Transport* transport,
                        DiscoveryManager* discovery, Scheduler* scheduler,
                        const char* params_json) {
    /* lifecycle 锁串行全程（⑯ R9）：cleanup 释放中途的并发 init
     * 在此等待，不再 memset 正在释放的 g。 */
    pthread_mutex_lock(&g_lifecycle_mutex);
    pthread_mutex_lock(&g_input_mutex);
    if (g_learner_initialized) {
        /* 未 cleanup 重 init 会泄漏 sample_buf、重初始化在用
         * mutex、重复订阅（⑯ R8）。显式拒绝，不静默叠加。 */
        pthread_mutex_unlock(&g_input_mutex);
        pthread_mutex_unlock(&g_lifecycle_mutex);
        LOG_ERROR("learner", "init without cleanup rejected");
        return -1;
    }
    g_accepting_inputs = 0;
    atomic_store(&g_learner_run_state, 0);
    g_disc_internal_added = 0;
    g_disc_explicit_added = 0;
    atomic_store(&g_save_failures, 0);
    atomic_store(&g_save_durability_failures, 0);
    atomic_store(&g_last_save_failed, 0);
    int rc = learner_init_setup_locked(bus, transport, discovery, scheduler,
                                       params_json);
    pthread_mutex_unlock(&g_input_mutex);
    if (rc == 0)
        rc = learner_subscribe_and_task_init(transport, discovery);
    if (rc == 0) {
        pthread_mutex_lock(&g_input_mutex);
        g_learner_initialized = 1;
        g_accepting_inputs = 1;
        /* 宽限锚从开始收帧算，不从配置解析算（⑯ R9）。 */
        g.init_wall_us = clock_now_monotonic_wall_us();
        pthread_mutex_unlock(&g_input_mutex);
    }
    pthread_mutex_unlock(&g_lifecycle_mutex);
    return rc;
}

static int learner_start(void) {
    /* 托管模式：node_start_managed 注册 taskbase 到调度器并派生工作线程跑
     * learner_execute()。节点不再 pthread_create 自建线程。
     * lifecycle 锁与 init/cleanup 串行（⑯ R9）。 */
    pthread_mutex_lock(&g_lifecycle_mutex);
    /* 入口守卫（⑯ R10 架构 G1）：未 init/cleanup 后 start 显式
     * 拒绝，不拿已释放状态注册调度器。 */
    if (!g_learner_initialized) {
        LOG_ERROR("learner", "start without init (or after cleanup) rejected");
        pthread_mutex_unlock(&g_lifecycle_mutex);
        return -1;
    }
    if (atomic_load(&g_learner_run_state) == 1) {
        LOG_WARN("learner", "start while running: idempotent no-op");
        pthread_mutex_unlock(&g_lifecycle_mutex);
        return 0;
    }
    if (atomic_load(&g_learner_run_state) == 2) {
        LOG_ERROR("learner", "start after stop rejected; cleanup+init to restart");
        pthread_mutex_unlock(&g_lifecycle_mutex);
        return -1;
    }
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        /* 可能已注册调度器再 task_start 失败：毒化为已停态，
         * 重试 start 会重复注册，须 cleanup+init（⑯ R10）。 */
        atomic_store(&g_learner_run_state, 2);
        LOG_WARN("learner", "node_start_managed failed: %d", rc);
        pthread_mutex_unlock(&g_lifecycle_mutex);
        return rc;
    }
    atomic_store(&g_learner_run_state, 1);
    LOG_INFO("learner", "started (managed) [state=%s]",
             statem_state_name(&g.sm, g.sm.current));
    node_announce_self(g.transport, &s_plugin);
    pthread_mutex_unlock(&g_lifecycle_mutex);
    return 0;
}

static void learner_stop(void) {
    /* task_stop 置 should_stop=true 并 join 工作线程（learner_execute 随即退出）。
     * launcher 保证 stop() 在 cleanup() 前调用，故此处阻塞 join 是安全的。
     * lifecycle 锁与 cleanup 串行（⑯ R9）：execute 不取该锁，join 不死锁。 */
    pthread_mutex_lock(&g_lifecycle_mutex);
    /* 入口守卫（⑯ R10）：未 init/未 start/重复 stop 一律 no-op，
     * 不锁零初始化或已 destroy 的 taskbase mutex。 */
    if (!g_learner_initialized || atomic_load(&g_learner_run_state) != 1) {
        pthread_mutex_unlock(&g_lifecycle_mutex);
        return;
    }
    task_stop(&g.taskbase);
    atomic_store(&g_learner_run_state, 2);
    /* stop 后不再收帧（⑯ R11 两席 G2）：旧实现 accepting 仍 1，
     * 回调继续落账、health 在源新鲜时仍报 0。原地 restart
     * 已显式拒绝，accepting 只由下一次 init 恢复。 */
    pthread_mutex_lock(&g_input_mutex);
    g_accepting_inputs = 0;
    pthread_mutex_unlock(&g_input_mutex);
    pthread_mutex_unlock(&g_lifecycle_mutex);
}

static void learner_cleanup(void) {
    /* lifecycle 锁串行全程（⑯ R9）：并发 init/第二次 cleanup 在此
     * 等待 teardown 全部完成，不再见 initialized=0 提前返回或
     * memset 释放中的 g。initialized 最后才清。 */
    pthread_mutex_lock(&g_lifecycle_mutex);
    pthread_mutex_lock(&g_input_mutex);
    if (!g_learner_initialized) {
        pthread_mutex_unlock(&g_input_mutex);
        pthread_mutex_unlock(&g_lifecycle_mutex);
        return;  /* init 失败/重复 cleanup：无资源可释放 */
    }
    /* 先停收再退订（⑯ R8）：在途回调取锁后见 accepting=0 丢弃，
     * 不会写进即将释放的状态；退订后不再有新回调。 */
    g_accepting_inputs = 0;
    Transport* transport = g.transport;
    pthread_mutex_unlock(&g_input_mutex);
    if (transport)
        learner_unsubscribe_all(transport);
    /* cleanup 自带 stop（⑯ R10 可靠性 G2）：宿主未先 stop 也
     * 先 join execute 再释放——task_stop 在 free/destroy 之前，
     * execute 不取 lifecycle 锁，持锁 join 不死锁。未 start
     * 时 taskbase 为 INITIALIZED 态 task_stop 直接返回 0。 */
    task_stop(&g.taskbase);
    atomic_store(&g_learner_run_state, 0);
    learner_unadvertise_discovery();
    task_base_destroy(&g.taskbase);
    /* 退出前最后保存一次 */
    if (g.model.loaded && g.train_step > 0) {
        pthread_mutex_lock(&g.model_mutex);
        int ret = learner_save_atomic_locked();
        pthread_mutex_unlock(&g.model_mutex);
        if (ret == 0)
            LOG_INFO("learner", "final save → %s (step=%d)", g.save_path, g.train_step);
        else if (ret == -2) {
            /* 与周期保存同分账（⑯ R8：旧 final save -2 只打日志
             * 不进 save_durability_failures）。 */
            atomic_fetch_add(&g_save_durability_failures, 1);
            LOG_WARN("learner", "final save committed, dir fsync unproven: %s (step=%d)",
                     g.save_path, g.train_step);
        } else {
            atomic_fetch_add(&g_save_failures, 1);
            atomic_store(&g_last_save_failed, 1);
            LOG_ERROR("learner", "final save failed: %s (step=%d)",
                      g.save_path, g.train_step);
        }
    }
    free(g.sample_buf);
    g.sample_buf = NULL;
    pthread_mutex_destroy(&g.buf_mutex);
    pthread_mutex_destroy(&g.model_mutex);
    pthread_mutex_lock(&g_input_mutex);
    g_learner_initialized = 0;  /* teardown 全部完成才清（⑯ R9） */
    pthread_mutex_unlock(&g_input_mutex);
    LOG_INFO("learner", "cleanup done");
    pthread_mutex_unlock(&g_lifecycle_mutex);
}

static int learner_health(void) {
    /* 与其它节点同口径 0/-1（旧返回 1）；模型未加载或保存
     * 失败锁存都报不健康，不假装在学。必填源在启动宽限
     * （10s）后仍未到或已恒 stale 同样不健康（⑯ R7 H1：
     * fusion 未接线时样本恒 stale 而 health 报 0 的形态）。 */
    pthread_mutex_lock(&g_input_mutex);
    int initialized = g_learner_initialized && g_accepting_inputs;
    int loaded = g.model.loaded;
    int save_failed = atomic_load(&g_last_save_failed);
    uint64_t init_wall_us = g.init_wall_us;
    uint64_t fusion_rx_us = g.fusion_rx_us;
    uint64_t planning_rx_us = g.planning_rx_us;
    pthread_mutex_unlock(&g_input_mutex);
    if (!initialized || !loaded) return -1;
    /* health 绑运行态（⑯ R11 两席 G2）：未 start/已 stop 的
     * 节点不在学，源再新鲜也不报绿。 */
    if (atomic_load(&g_learner_run_state) != 1) return -1;
    if (atomic_load(&g_unsubscribe_failures) > 0) return -1;
    if (save_failed) return -1;
    uint64_t now_us = clock_now_monotonic_wall_us();
    if (init_wall_us != 0 && now_us >= init_wall_us &&
        now_us - init_wall_us > 10000000ULL &&
        (!learner_fresh(now_us, fusion_rx_us,
                        LEARNER_MAX_INPUT_AGE_US) ||
         !learner_fresh(now_us, planning_rx_us,
                        LEARNER_MAX_INPUT_AGE_US)))
        return -1;
    return 0;
}

static NodePlugin s_plugin = {
    .api_version   = NODE_PLUGIN_API_VERSION,
    .name          = "learner",
    .version       = "1.0.0",
    .description   = "On-vehicle incremental SGD fine-tuning (Stage 3)",
    .input_topics  = s_inputs,
    .output_topics = s_outputs,
    .init          = learner_init,
    .start         = learner_start,
    .stop          = learner_stop,
    .cleanup       = learner_cleanup,
    .health        = learner_health,
    .taskbase      = &g.taskbase,   /* v2: 托管模式钩子，指向嵌入的 TaskBase */
};

NodePlugin* node_get_plugin(void) { return &s_plugin; }
