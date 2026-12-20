/**
 * manual_drive_node.c — 终端 WASD 键盘侧车工具（游戏模式）
 *
 * 用键盘直接驾驶 ego 车辆。把按键映射成 ControlRaw 发布到
 * control/raw_cmd，经 safety_control 仲裁后由 safety 独占发布
 * control/cmd 驱动 ego（⑭ R6：游戏模式不再绕过安全包络直发出口，
 * manual 管线含 safety_control，替代的是 control_node 规则主干）。
 *
 * 设计要点：
 *   - init() 用 termios 把 stdin 设为 raw + 非阻塞模式，保存原状态供 shutdown 恢复
 *   - execute() 主循环 20Hz 调用 manual_tick()，每帧 read(STDIN_FILENO) 非阻塞读键盘
 *   - 按键映射（连续按住式，靠 raw 终端的按键重复事件维持"按住"语义）：
 *       w/W  throttle 斜坡升到 1.0，松开衰减到 0
 *       s/S  brake    斜坡升到 1.0，松开衰减到 0
 *       a/A  steering 斜坡到 -0.25 rad，松开自动回中
 *       d/D  steering 斜坡到 +0.25 rad，松开自动回中
 *       空格  手刹：立即 brake=1.0, throttle=0
 *       q/Q  退出节点（返回 -1，shutdown 恢复终端）
 *   - 每帧用 ControlRaw_serialize 序列化 + transport_publish("control/raw_cmd")
 *   - 每帧打印 [manual] 状态行
 *
 * 话题契约：
 *   输入: control/raw_cmd/text（control 独有文本镜像，raw 单写者冲突检测）
 *         control/cmd/text（safety 文本镜像，下游仲裁出口存活证明）
 *   输出: control/raw_cmd (ControlRaw 二进制，safety 仲裁后出口)
 *
 * 单写者（⑭ R5/R6）：control/cmd 只有 safety 写；control/raw_cmd
 * 由 control 与 manual 二选一。配置层 topic_contract gate 按
 * library 身份禁止同一 pipeline 两个进程发布任一单写者 topic；
 * 运行层本节点订阅 control 独有的 control/raw_cmd/text（manual
 * 自己只发 raw 二进制、不发 text），一旦观测到 control 在写 raw
 * 即锁存冲突、永久停发并 health 失败（让出规则输入，不抢写；
 * control 停发也不自动恢复，须重启 pipeline 重新判定写者）。
 * 下游存活：safety 的 control/cmd/text 镜像证明仲裁出口在场；
 * 宽限后无镜像/镜像陈旧 health 失败（raw 无人消费不得假装驾驶）。
 *
 * 典型 pipeline_manual.json 配置:
 *   {
 *     "name": "manual_drive",
 *     "library_path": "build/lib/libmanual_drive_node.so",
 *     "auto_start": true,
 *     "subscribe": ["control/raw_cmd/text", "control/cmd/text"],
 *     "publish": [{"topic": "control/raw_cmd", "type": "ControlRaw"}]
 *   （同管线须含 safety_control 消费 raw 并独占发布 control/cmd）
 *   }
 *
 * 编译依赖: adas_msgs_gen.h (ControlCmd_serialize)，随构建生成。
 */

#include "node_plugin.h"
#include "adas_msgs_gen.h"
#include "transport.h"
#include "discovery.h"
#include "logger.h"
#include "safety_arbiter.h"  /* 单写者冲突锁存纯逻辑（与单测共用） */
#include "clock_service.h"   /* 宿主单调钟：操作者存活戳不跟 sim 时间走 */

#include <termios.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <stdatomic.h>
#include <time.h>

/* ── 常量 ─────────────────────────────────────────────────── */

#define MANUAL_TICK_HZ        20
#define MANUAL_TICK_US        (1000000u / MANUAL_TICK_HZ)
#define MANUAL_ACCEL_RATE     1.5f   /* throttle 升/衰减率 (1/s) */
#define MANUAL_BRAKE_RATE     3.5f   /* brake    升/衰减率 (1/s) */
#define MANUAL_STEER_RATE     2.0f   /* steering 升/回中率 (rad/s) */
#define MANUAL_STEER_MAX      0.25f  /* 物理层钳位 (rad) */
#define MANUAL_DT             (1.0f / (float)MANUAL_TICK_HZ)
/* ControlRaw 类型 ID 以生成头为准（CONTROLRAW_TYPE_ID），不手抄。 */

/* ── 节点状态 ─────────────────────────────────────────────── */

static struct {
    Transport*        transport;
    DiscoveryManager* discovery;
    Scheduler*        scheduler;

    /* 托管模式：嵌入 TaskBase，由 node_start_managed 派生线程跑 manual_execute */
    TaskBase          taskbase;

    /* 控制状态（持续按住式斜坡） */
    float    throttle;     /* [0,1] */
    float    brake;        /* [0,1] */
    float    steering;     /* [-0.25, 0.25] rad */
    uint32_t seq;

    /* 当前 tick 按键状态（按住=1，松开=0） */
    int key_w, key_s, key_a, key_d;

    /* control/raw_cmd 单写者冲突锁存（⑭ R6）：观测到 control 的
     * control/raw_cmd/text 即置 1 且单调不回退，manual_tick 停发。
     * 回调线程写、tick/health 线程读 → atomic，不用 volatile 冒充同步。 */
    atomic_int writer_conflict;
    /* safety 下游存活：control/cmd/text 镜像到达戳（monotonic us，
     * 回调写 health 读 → atomic）；started_us 为 init 时刻（宽限锚）。 */
    atomic_ullong last_safety_mirror_us;
    unsigned long long started_us;
    /* 最近一帧 raw 发布是否成功（序列化/transport rc）：失败 health
     * 不得报绿；后续成功帧恢复。 */
    atomic_int publish_ok;
    /* 已成功订阅数（⑭ R7）：init 部分失败回滚 / cleanup 退订 /
     * re-init 先退旧订都以此计数为准，订阅表 kManualSubs 单源。 */
    int subscribed_count;
    /* 操作者输入通道死亡锁存（⑭ R7）：stdin EOF/读错误后置 1，
     * tick 改发 brake hold + health -1——旧实现 EOF 与无按键同为
     * read 返回 0，油门/刹车衰减到 0 后 20Hz 零指令滑行且
     * health 报绿，操作者通道已死与松手滑行不可区分。 */
    atomic_int input_dead;
    int stdin_is_tty;
    int stdin_flags_saved;
    int orig_stdin_flags;
} g;

/* atomic 只初始化一次（⑭ R7）：re-init 时对已初始化 atomic 再
 * memset+atomic_init 是未定义行为，生命周期口径定案为首 init
 * atomic_init、后续 atomic_store 复位。 */
static int g_atomics_inited = 0;

static unsigned long long manual_now_us(void) {
    /* 存活判定量的是真实流逝（safety 镜像多久没来），sim 时钟暂停/
     * 回放时不得把陈旧镜像装新鲜，故用宿主单调墙钟而非 clock_now_us。 */
    return (unsigned long long)clock_now_monotonic_wall_us();
}

/* control 在写 control/raw_cmd 的证据：其独有文本镜像
 * control/raw_cmd/text 到达（manual 自己从不发该 topic）。
 * 锁存后停发让出规则输入。 */
static void on_foreign_raw_text(const Message* msg, void* user_data) {
    (void)msg; (void)user_data;
    int prev = atomic_load(&g.writer_conflict);
    if (!prev) {
        atomic_store(&g.writer_conflict,
                     safety_cmd_writer_conflict_next(prev, 1));
        LOG_ERROR("manual_drive",
                  "control/raw_cmd writer conflict: control is publishing "
                  "(control/raw_cmd/text seen); manual_drive stops publishing "
                  "control/raw_cmd permanently (restart pipeline to re-arbitrate)");
    }
}

/* safety 在消费 raw 并写出口的证据：control/cmd/text 镜像到达。
 * 只打存活戳，不作冲突判定（safety 是预期下游）。 */
static void on_safety_cmd_text(const Message* msg, void* user_data) {
    (void)msg; (void)user_data;
    atomic_store(&g.last_safety_mirror_us, manual_now_us());
}

/* 终端原状态保存（shutdown 时恢复） */
static struct termios g_orig_termios;
static int            g_termios_saved = 0;

/* ── 终端 raw 模式 ──────────────────────────────────────────── */

static int terminal_set_raw(void) {
    if (tcgetattr(STDIN_FILENO, &g_orig_termios) != 0) {
        LOG_WARN("manual_drive", "tcgetattr failed: %s", strerror(errno));
        return -1;
    }
    g_termios_saved = 1;

    struct termios raw = g_orig_termios;
    /* 关闭规范模式 + 回显 + 信号生成（防止 Ctrl-C 等误触 SIGINT 退出 pipeline） */
    raw.c_lflag &= ~(ICANON | ECHO | ECHOE | ECHOK | ECHONL | ISIG);
    raw.c_iflag &= ~(IXON | IXOFF | ICRNL | INLCR | IGNCR);
    raw.c_oflag &= ~OPOST;
    raw.c_cc[VMIN]  = 0;   /* 非阻塞：无数据立即返回 0 */
    raw.c_cc[VTIME] = 0;

    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
        LOG_WARN("manual_drive", "tcsetattr(raw) failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static void terminal_restore(void) {
    if (g.stdin_flags_saved) {
        fcntl(STDIN_FILENO, F_SETFL, g.orig_stdin_flags);
        g.stdin_flags_saved = 0;
    }
    if (!g_termios_saved) return;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig_termios) != 0) {
        fprintf(stderr, "[manual] WARNING: failed to restore terminal\n");
    }
    g_termios_saved = 0;
}

/* ── 单帧 tick：读键盘 + 更新状态 + 发布 ControlCmd ─────────── */
/* 返回 -1 表示请求节点退出（'q' 按下），0 表示继续。 */
static int manual_tick(void) {
    /* 每帧重置按键状态，靠本帧 read 命中重新置位。
     * raw 终端下按住键会产生重复输入事件，松开后停止，故此模式可表达"按住"。 */
    g.key_w = 0; g.key_s = 0; g.key_a = 0; g.key_d = 0;

    /* 非阻塞读所有可用按键事件 */
    uint8_t buf[64];
    ssize_t n;
    while ((n = read(STDIN_FILENO, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            switch (buf[i]) {
                case 'w': case 'W': g.key_w = 1; break;
                case 's': case 'S': g.key_s = 1; break;
                case 'a': case 'A': g.key_a = 1; break;
                case 'd': case 'D': g.key_d = 1; break;
                case ' ':  /* 手刹：立即满刹 + 零油门 */
                    g.brake    = 1.0f;
                    g.throttle = 0.0f;
                    break;
                case 'q': case 'Q':
                    LOG_INFO("manual_drive", "quit key pressed, exiting");
                    return -1;
                default: break;
            }
        }
    }
    /* 输入通道死亡判定（⑭ R7）：tty 上 VMIN=0 时无按键 read 返回
     * 0 是常态；非 tty（pipe/文件//dev/null）read 返回 0 是 EOF。
     * 读错误（非 EAGAIN/EINTR）同理。锁存后 tick 改发 brake
     * hold、health -1，不得零指令滑行假装操作者在场。 */
    if (!atomic_load(&g.input_dead) &&
        ((n == 0 && !g.stdin_is_tty) ||
         (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
          errno != EINTR))) {
        atomic_store(&g.input_dead, 1);
        LOG_ERROR("manual_drive",
                  "operator input channel dead (stdin %s); "
                  "holding brake, health failing",
                  n == 0 ? "EOF" : strerror(errno));
    }

    /* 油门斜坡：按住升到 1.0，松开衰减到 0 */
    if (g.key_w) {
        g.throttle += MANUAL_ACCEL_RATE * MANUAL_DT;
        if (g.throttle > 1.0f) g.throttle = 1.0f;
    } else {
        g.throttle -= MANUAL_ACCEL_RATE * MANUAL_DT;
        if (g.throttle < 0.0f) g.throttle = 0.0f;
    }

    /* 刹车斜坡：按住升到 1.0，松开衰减到 0（手刹 brake=1 也按此衰减回 0） */
    if (g.key_s) {
        g.brake += MANUAL_BRAKE_RATE * MANUAL_DT;
        if (g.brake > 1.0f) g.brake = 1.0f;
    } else {
        g.brake -= MANUAL_BRAKE_RATE * MANUAL_DT;
        if (g.brake < 0.0f) g.brake = 0.0f;
    }

    /* 转向斜坡：a → -0.25，d → +0.25，松开（或同时按 a+d）回中 */
    if (g.key_a && !g.key_d) {
        g.steering -= MANUAL_STEER_RATE * MANUAL_DT;
        if (g.steering < -MANUAL_STEER_MAX) g.steering = -MANUAL_STEER_MAX;
    } else if (g.key_d && !g.key_a) {
        g.steering += MANUAL_STEER_RATE * MANUAL_DT;
        if (g.steering > MANUAL_STEER_MAX) g.steering = MANUAL_STEER_MAX;
    } else {
        if (g.steering > 0.0f) {
            g.steering -= MANUAL_STEER_RATE * MANUAL_DT;
            if (g.steering < 0.0f) g.steering = 0.0f;
        } else if (g.steering < 0.0f) {
            g.steering += MANUAL_STEER_RATE * MANUAL_DT;
            if (g.steering > 0.0f) g.steering = 0.0f;
        }
    }

    /* 钳位保险（防数值漂移） */
    if (g.throttle < 0.0f) g.throttle = 0.0f;
    if (g.throttle > 1.0f) g.throttle = 1.0f;
    if (g.brake    < 0.0f) g.brake    = 0.0f;
    if (g.brake    > 1.0f) g.brake    = 1.0f;
    if (g.steering < -MANUAL_STEER_MAX) g.steering = -MANUAL_STEER_MAX;
    if (g.steering >  MANUAL_STEER_MAX) g.steering =  MANUAL_STEER_MAX;

    /* 输入死亡：油门归零 + 满刹 hold（转向已按无按键回中衰减）。
     * 仍走 raw 发布经 safety 仲裁，不直发出口。 */
    if (atomic_load(&g.input_dead)) {
        g.throttle = 0.0f;
        g.brake    = 1.0f;
    }

    /* 单写者冲突锁存（⑭ R6）：control 在写 raw 时 manual 停发，
     * 不与规则主干抢输入；状态行保留让操作者看见为何无响应。 */
    if (atomic_load(&g.writer_conflict)) {
        fprintf(stderr, "[manual] writer conflict latched: not publishing\n");
        return 0;
    }

    /* 序列化 + 发布 ControlRaw（经 safety 仲裁出口，不直发 cmd）。
     * 序列化/发布 rc 全查：失败置 publish_ok=0 使 health 显形，
     * 不得静默丢帧还报健康。 */
    ControlRaw raw;
    memset(&raw, 0, sizeof(raw));
    raw.seq        = g.seq++;
    raw.throttle   = g.throttle;
    raw.brake      = g.brake;
    raw.steering   = g.steering;
    raw.speed      = 0.0f;   /* manual 无 ego 速度源，safety 用 fusion 状态 */
    raw.target     = 0.0f;
    raw.error      = 0.0f;
    raw.cte        = 0.0f;
    snprintf(raw.mode, sizeof(raw.mode), "MANUAL");
    raw.confidence = 1.0f;   /* 操作者指令：规则主干口径 */
    raw.turn_signal = 0;
    raw.hazard     = (g.brake > 0.95f);
    raw.gear       = GEAR_DRIVE;

    uint8_t sbuf[64];
    size_t  slen = sizeof(sbuf);
    int rc = ControlRaw_serialize(&raw, sbuf, &slen);
    if (rc == 0)
        rc = transport_publish(g.transport, "control/raw_cmd",
                               sbuf, (uint32_t)slen);
    if (rc != 0) {
        if (atomic_exchange(&g.publish_ok, 0))
            LOG_ERROR("manual_drive",
                      "control/raw_cmd publish failed rc=%d", rc);
    } else {
        atomic_store(&g.publish_ok, 1);
    }

    fprintf(stderr, "[manual] throttle=%.2f brake=%.2f steer=%.3f\n",
            g.throttle, g.brake, g.steering);
    return 0;
}

/* ── 托管模式主循环（execute） ─────────────────────────────── */

static int manual_execute(TaskBase* task) {
    pthread_setname_np(pthread_self(), "manual_drv");
    while (!task->should_stop) {
        usleep(MANUAL_TICK_US);
        if (task->should_stop) break;
        if (manual_tick() != 0) break;  /* 'q' 触发退出 */
    }
    return 0;
}

/* 托管模式虚函数表：仅实现 execute()（完整主循环）。 */
static const TaskInterface manual_vtable = {
    .execute = manual_execute,
};

/* ── NodePlugin 生命周期 ──────────────────────────────────── */

static const char* s_inputs[]  = { "control/raw_cmd/text", "control/cmd/text", NULL };
static const char* s_outputs[] = { "control/raw_cmd", NULL };
static NodePlugin  s_plugin;

/* 订阅表单源（⑭ R7）：init 顺序订阅、部分失败回滚、cleanup 退订、
 * re-init 退旧订共用同一张表，增删订阅只改一处，防回滚漏退订
 * （launcher 对 init 失败节点随即 dlclose，残留回调指向已卸载
 * .so，后续发布即跳入解除映射内存）。 */
static const struct { const char* topic; MessageCallback cb; } kManualSubs[] = {
    { "control/raw_cmd/text", on_foreign_raw_text },
    { "control/cmd/text",     on_safety_cmd_text },
};
#define MANUAL_SUB_COUNT ((int)(sizeof(kManualSubs) / sizeof(kManualSubs[0])))

static void manual_unsubscribe_all(void) {
    while (g.subscribed_count > 0) {
        g.subscribed_count--;
        if (g.transport)
            transport_unsubscribe_ex(g.transport,
                                     kManualSubs[g.subscribed_count].topic,
                                     kManualSubs[g.subscribed_count].cb,
                                     NULL);
    }
}

static int manual_init(MessageBus* bus, Transport* transport,
                       DiscoveryManager* discovery, Scheduler* scheduler,
                       const char* params_json) {
    (void)bus; (void)params_json;

    /* re-init：先退旧订（用旧 transport），不得双份订阅叠加。 */
    if (g.subscribed_count > 0) manual_unsubscribe_all();

    if (!g_atomics_inited) {
        memset(&g, 0, sizeof(g));
        atomic_init(&g.writer_conflict, 0);
        atomic_init(&g.last_safety_mirror_us, 0);
        atomic_init(&g.publish_ok, 1);
        atomic_init(&g.input_dead, 0);
        g_atomics_inited = 1;
    } else {
        atomic_store(&g.writer_conflict, 0);
        atomic_store(&g.last_safety_mirror_us, 0);
        atomic_store(&g.publish_ok, 1);
        atomic_store(&g.input_dead, 0);
        g.throttle = g.brake = g.steering = 0.0f;
        g.seq = 0;
        g.key_w = g.key_s = g.key_a = g.key_d = 0;
        g.subscribed_count = 0;
    }
    g.started_us = manual_now_us();
    g.transport = transport;
    g.discovery = discovery;
    g.scheduler = scheduler;

    /* stdin 非阻塞（tty 与 pipe 同口径）：pipe 无数据时 read 返回
     * -1/EAGAIN、EOF 返回 0，tick 才能区分「没按键」与「通道
     * 已死」；tty 靠 VMIN=0 返回 0。原 flags 保存供 cleanup 恢复。 */
    g.stdin_is_tty = isatty(STDIN_FILENO) ? 1 : 0;
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0 && fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) == 0) {
        g.orig_stdin_flags = flags;
        g.stdin_flags_saved = 1;
    }
    if (g.stdin_is_tty) {
        if (terminal_set_raw() != 0)
            LOG_WARN("manual_drive", "failed to set raw terminal; "
                     "keyboard input may not work in this environment");
    } else {
        LOG_WARN("manual_drive",
                 "stdin is not a tty; operator input via pipe/file, "
                 "EOF will latch brake hold + health failure");
    }

    /* 订阅/广播 rc 全查（⑭ R6）：冲突检测订阅失败 = 单写者防线
     * 不存在，下游存活订阅失败 = 无从证明 safety 在场，任一失败
     * init 直接失败（fail-closed），不得带病启动还报健康。
     * manual 管线里 raw_cmd/text 无发布者时订阅本身仍成功（悬空
     * 是预期形态，config allow_hung_subs 登记），rc 失败指订阅
     * 机制本身拒绝，与有无发布者无关。 */
    for (int i = 0; i < MANUAL_SUB_COUNT; i++) {
        if (transport_subscribe(transport, kManualSubs[i].topic,
                                kManualSubs[i].cb, NULL) != 0) {
            LOG_ERROR("manual_drive",
                      "subscribe %s failed; refusing to start without "
                      "writer-conflict/downstream-liveness detection",
                      kManualSubs[i].topic);
            manual_unsubscribe_all();  /* 回滚已成功的前序订阅 */
            terminal_restore();
            return -1;
        }
        g.subscribed_count++;
    }
    if (transport_advertise(transport, "control/raw_cmd",
                            CONTROLRAW_TYPE_ID) != 0) {
        LOG_ERROR("manual_drive",
                  "advertise control/raw_cmd failed; refusing to start");
        manual_unsubscribe_all();
        terminal_restore();
        return -1;
    }
    /* discovery 只是拓扑声明（共享容量满时失败），不作致命门，
     * 但失败须出声，不得静默。 */
    if (discovery_advertise(discovery, "control/raw_cmd",
                            CONTROLRAW_TYPE_ID, CAP_PUBLISHER,
                            MANUAL_TICK_HZ) != 0)
        LOG_WARN("manual_drive", "discovery advertise control/raw_cmd failed");

    /* 托管模式：初始化嵌入的 TaskBase 并挂上 vtable */
    TaskConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.name, sizeof(cfg.name), "manual_drive");
    cfg.priority         = TASK_PRIORITY_NORMAL;
    cfg.max_frequency_hz = (double)MANUAL_TICK_HZ;
    cfg.enable_stats     = true;
    if (task_base_init(&g.taskbase, &manual_vtable, &cfg) != 0) {
        LOG_WARN("manual_drive", "task_base_init failed");
        manual_unsubscribe_all();
        terminal_restore();
        return -1;
    }

    LOG_INFO("manual_drive",
             "initialized: WASD drive @ %dHz (w=throttle s=brake "
             "a/d=steer space=handbrake q=quit)", MANUAL_TICK_HZ);
    return 0;
}

static int manual_start(void) {
    /* 托管模式：node_start_managed 注册 taskbase 到调度器并派生工作线程跑
     * manual_execute()。 */
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_WARN("manual_drive", "node_start_managed failed: %d", rc);
        return rc;
    }
    LOG_INFO("manual_drive", "started (managed, %dHz tick)", MANUAL_TICK_HZ);
    node_announce_self(g.transport, &s_plugin);
    return 0;
}

static void manual_stop(void) {
    /* task_stop 置 should_stop=true 并 join 工作线程（manual_execute 随即退出）。
     * launcher 保证 stop() 在 cleanup() 前调用，故此处阻塞 join 是安全的。 */
    task_stop(&g.taskbase);
}

static void manual_cleanup(void) {
    /* stop() 已 join 线程；此处再 task_stop 一次作幂等保险，随后释放 TaskBase 资源。 */
    task_stop(&g.taskbase);
    task_base_destroy(&g.taskbase);
    /* 退订并等待在途回调完成（⑭ R7）：cleanup 后 launcher 可能
     * dlclose，残留回调不得指向已卸载代码。 */
    manual_unsubscribe_all();
    /* 必须无条件恢复原 termios 状态，否则用户终端会停留在 raw 模式 */
    terminal_restore();
    LOG_INFO("manual_drive", "cleanup done");
}

static int manual_health(void) {
    /* 冲突锁存即不健康：规则输入已被 control 接管，manual 名存
     * 实亡，不得继续报健康掩盖双写者配置错误。发布失败同理。
     * 下游 safety 镜像宽限后仍缺席/陈旧：raw 无人消费、车不动，
     * 报不健康而不是假装在驾驶。 */
    if (atomic_load(&g.writer_conflict)) return -1;
    if (atomic_load(&g.input_dead)) return -1;
    if (!atomic_load(&g.publish_ok)) return -1;
    if (!safety_manual_downstream_healthy(
            manual_now_us(), g.started_us,
            atomic_load(&g.last_safety_mirror_us)))
        return -1;
    return 0;
}

static NodePlugin s_plugin = {
    .api_version   = NODE_PLUGIN_API_VERSION,
    .name          = "manual_drive",
    .version       = "1.0.0",
    .description   = "Terminal WASD keyboard driver (publishes control/raw_cmd via safety)",
    .input_topics  = s_inputs,
    .output_topics = s_outputs,
    .init          = manual_init,
    .start         = manual_start,
    .stop          = manual_stop,
    .cleanup       = manual_cleanup,
    .health        = manual_health,
    .taskbase      = &g.taskbase,   /* v2: 托管模式钩子 */
};

NodePlugin* node_get_plugin(void) { return &s_plugin; }
