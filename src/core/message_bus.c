/**
 * message_bus.c — 轻量级进程内消息总线实现
 *
 * 特性：
 *  - Pub/Sub：异步环形缓冲队列 + 后台分发线程
 *  - Req/Reply：同步 RPC，带超时
 *  - 零拷贝：发布者线程直接调用订阅者回调，无内存拷贝
 *  - 通配符 "*" 订阅所有主题
 */

#include "message_bus.h"
#include "error_codes.h"
#include "clock_service.h"
#include "platform_pal.h"
#include "logger.h"
#include "serializer.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <time.h>
#include <stdatomic.h>
#include <unistd.h>

/* ── 分片分发线程数 ─────────────────────────────────────
 * 用 N 个分发线程并行处理回调，把单分发线程的吞吐上限抬起来。
 * 原理：多个生产者 message_bus_publish 按 msg_id % N 分片入队，
 * 每个分发线程独占一条队列（各自锁），并发 pop 并分发回调。
 * 各分片队列之间无竞争；订阅表/统计仍由 sub_mutex/topic_mutex 保护，
 * 因此并发安全依赖这些既有互斥锁，改动风险低。 */
#define MSG_BUS_DISPATCH_THREADS 4

/* 发布热路径 topic 查找缓存的槽位数（直接映射；必须是 2 的幂）。 */
#define BUS_TOPIC_CACHE_SLOTS 64

/* ── QoS 决策位（打包进 topic_entries[].qos_packed 高 32 位，热路径免锁读） ──
 * 仅发布端做 depth 判断需要这几个位。lifespan/deadline 同理打包进
 * qos_timing_packed 单原子供分发侧免锁读：旧实现分发侧无锁读 plain
 * qos.lifespan_ms/deadline_ms、set_topic_qos 持 topic_mutex 写整个
 * qos 结构，是与 seqlock plain 字段同族的数据竞争 UB。
 * 默认（无任何位）= QOS_DROP_OLDEST + best_effort。 */
#define QOS_FLAG_RELIABLE    (1u << 0)   /**< reliability == QOS_RELIABLE → 等效 QOS_BLOCK */
#define QOS_FLAG_DROP_LATEST (1u << 1)   /**< policy == QOS_DROP_LATEST */
#define QOS_FLAG_BLOCK       (1u << 2)   /**< policy == QOS_BLOCK */

/* ── Subscriber entry ─────────────────────────────────── */

/* seqlock 读者（分发快照/count_active_subscribers）不持 sub_mutex，
 * 写者持锁修改：字段若是 plain，读者与写者并发读写同一对象在 C11
 * 下是数据竞争 UB（TSAN 必报），seqlock 校验只能丢弃撕裂快照、
 * 不能使竞争本身合法。故订阅表全部字段原子化：topic 按 8 字节块
 * 原子存取（64B=8 块），撕裂读只会得到混合 topic，随后被 seq
 * 校验丢弃重试；callback/user_data/active/sub_count 同为原子。 */
#define SUB_TOPIC_CHUNKS (MSG_BUS_MAX_TOPIC_LEN / 8)
typedef struct {
    atomic_uint_fast64_t topic_chunks[SUB_TOPIC_CHUNKS];
    _Atomic(MessageCallback) callback;
    _Atomic(void*)           user_data;
    atomic_bool              active;
    atomic_int      in_flight;  /**< 当前在途分发回调数：dispatch_message 持有
                                  *   快照期间 +1，回调返回后 -1。unsubscribe_ex
                                  *   等到 0 才放行，防止回调访问已释放的 user_data
                                  *   （协程 awaitable 在 await_resume 反注册后即析构）。
                                  *   改为原子：多分发线程并发快照时须原子增减。*/
} SubEntry;

static void sub_topic_store(SubEntry* e, const char* topic) {
    char buf[MSG_BUS_MAX_TOPIC_LEN] = {0};
    size_t n = strlen(topic);
    if (n >= sizeof(buf)) n = sizeof(buf) - 1;
    memcpy(buf, topic, n);
    for (int i = 0; i < SUB_TOPIC_CHUNKS; i++) {
        uint64_t w;
        memcpy(&w, buf + i * 8, 8);
        atomic_store_explicit(&e->topic_chunks[i], w, memory_order_relaxed);
    }
}
static void sub_topic_load(const SubEntry* e, char out[MSG_BUS_MAX_TOPIC_LEN]) {
    for (int i = 0; i < SUB_TOPIC_CHUNKS; i++) {
        uint64_t w = atomic_load_explicit(
            (atomic_uint_fast64_t*)&e->topic_chunks[i], memory_order_relaxed);
        memcpy(out + i * 8, &w, 8);
    }
    out[MSG_BUS_MAX_TOPIC_LEN - 1] = '\0';
}

typedef struct {
    char             topic[MSG_BUS_MAX_TOPIC_LEN];
    ZeroCopyCallback callback;
    void*            user_data;
    bool             active;
    atomic_int       in_flight;  /**< 在途零拷贝回调数：publish_zero_copy 快照时 +1，
                                  *   回调返回后 -1。unsubscribe_zero_copy 等到 0
                                  *   才放行，防 user_data 在回调期间被释放。
                                  *   槽位复用时绝不重置（见 SubEntry 同款注释）。*/
} ZcSubEntry;

typedef struct {
    char           topic[MSG_BUS_MAX_TOPIC_LEN];
    ServiceHandler handler;
    void*          user_data;
    bool           active;
    atomic_int     in_flight;  /**< 在途 service handler 数：分发线程快照时 +1，
                                *   handler 返回后 -1。unregister_service 等到 0
                                *   才放行；handler 在 svc_mutex 外执行。*/
} SvcEntry;

/* ── Ring buffer for async messages ──────────────────── */

typedef struct {
    /* 存 Message* 而非 Message 值：Message 内联 data[MSB_BUS_MAX_DATA_SIZE]=64KB，
     * 若按值存储，入队/出队各拷贝一次完整 64KB（memset 也 64KB），是压测吞吐瓶颈
     * （~70K 条/秒 ≈ 9GB/s memcpy）。改为堆分配 + 指针传递后，队列只搬 8 字节指针，
     * 拷贝从 128KB/条 降到 ~0，吞吐转为受 mutex/线程约束。 */
    Message*   msgs[MSG_BUS_QUEUE_SIZE];
    uint32_t   head;      /* next write position */
    uint32_t   tail;      /* next read position  */
    uint32_t   count;
    pthread_mutex_t mutex;
    pthread_cond_t  not_empty;
    pthread_cond_t  not_full;
} RingBuffer;

/* GCC14+：同布局匿名 struct 也是不同完整类型，命名后 create/cast 共用一型。 */
typedef struct MsgBusDispatchCtx {
    MessageBus* bus;
    RingBuffer* shard;
    int         tid;
} MsgBusDispatchCtx;

/* ── Req/Reply state ──────────────────────────────────── */

typedef struct {
    uint32_t  req_id;
    Message   reply;
    bool      done;
    bool      aborted;   /**< destroy 时置位：唤醒等待者并以 ERR_BUSY 返回 */
    int       error;     /**< done 时的错误码（0=reply 有效；如 ERR_NOT_FOUND） */
    pthread_mutex_t mutex;
    pthread_cond_t  cond;
} ReplySlot;

#define MAX_PENDING_REPLIES 16

/* ── Remap table entry ────────────────────────────────── */

#define BUS_MAX_REMAPS 32

typedef struct {
    char from[MSG_BUS_MAX_TOPIC_LEN];
    char to[MSG_BUS_MAX_TOPIC_LEN];
    bool active;
} RemapEntry;

/* ── Message 池 ───────────────────────────────────────────
 * Message 内联 data[MSG_BUS_MAX_DATA_SIZE]=64KB，每消息 malloc/free 一次 64KB
 * 是发布/分发两端隐藏的热路径开销（单生产者实测 ~8µs/条，几乎全耗在分配器）。
 * 用互斥保护的空闲链表复用已消费的 Message 块，把每消息一次 64KB 分配摊薄为
 * 一次短临界区（取/还都是 O(1)）。
 *
 * 注意：早期版本用 Treiber 无锁栈（CAS on head），在高并发（4 生产者 + 4 分发
 * 线程 + 驱逐）下触发经典 ABA：同一节点被并发 pop 两次 → double-alloc → 
 * double-free（glibc "double free or corruption" 崩溃）。互斥空闲链表无 ABA，
 * 正确性优先；临界区 ~ns 级，相比 64KB 分配仍是数量级提升。 */
#define MSG_POOL_MAX 1024

typedef struct {
    Message*        head;    /* 空闲链表头 */
    int             count;   /* 池内块数（上限判定） */
    pthread_mutex_t mutex;   /* 短临界区互斥，杜绝 ABA/double-free */
} MsgPool;

/* 归还一块已消费的 Message 到池（池满则释放，避免内存无界增长） */
static void msg_pool_push(MsgPool* p, Message* m) {
    pthread_mutex_lock(&p->mutex);
    if (p->count >= MSG_POOL_MAX) {
        pthread_mutex_unlock(&p->mutex);
        free(m);
        return;
    }
    m->_pool_next = p->head;
    p->head = m;
    p->count++;
    pthread_mutex_unlock(&p->mutex);
}

/* 从池取一块（池空返回 NULL，由调用方 malloc 兜底） */
static Message* msg_pool_take(MsgPool* p) {
    pthread_mutex_lock(&p->mutex);
    Message* m = p->head;
    if (m) {
        p->head = m->_pool_next;
        p->count--;
    }

    pthread_mutex_unlock(&p->mutex);
    return m;
}

static void msg_release_loaned(Message* msg) {
    if (msg && msg->_loaned_data && msg->_loaned_release) {
        msg->_loaned_release((void*)msg->_loaned_data, msg->_loaned_release_ctx);
    }
    if (msg) {
        msg->_loaned_data = NULL;
        msg->_loaned_release = NULL;
        msg->_loaned_release_ctx = NULL;
    }
}

/* ── Per-topic latency ring buffer (for p50/p99) ─────── */

#define BUS_LATENCY_RING_SIZE 128

typedef struct {
    uint64_t samples[BUS_LATENCY_RING_SIZE];
    uint32_t head;   /**< next write position */
    uint32_t count;  /**< number of valid entries (≤ BUS_LATENCY_RING_SIZE) */
} LatencyRing;

static void lat_ring_push(LatencyRing* r, uint64_t latency_us) {
    r->samples[r->head] = latency_us;
    r->head = (r->head + 1) % BUS_LATENCY_RING_SIZE;
    if (r->count < BUS_LATENCY_RING_SIZE) r->count++;
}

static int cmp_u64_bus(const void* a, const void* b) {
    uint64_t ua = *(const uint64_t*)a;
    uint64_t ub = *(const uint64_t*)b;
    return (ua > ub) - (ua < ub);
}

/** Compute p50/p99 from ring buffer. Must be called with topic_mutex held. */
static void lat_ring_percentiles(const LatencyRing* r,
                                  uint64_t* out_p50, uint64_t* out_p99) {
    *out_p50 = 0;
    *out_p99 = 0;
    if (r->count == 0) return;

    uint64_t sorted[BUS_LATENCY_RING_SIZE];
    uint32_t n = r->count;
    uint32_t start = (r->head + BUS_LATENCY_RING_SIZE - n) % BUS_LATENCY_RING_SIZE;
    for (uint32_t i = 0; i < n; i++)
        sorted[i] = r->samples[(start + i) % BUS_LATENCY_RING_SIZE];

    qsort(sorted, n, sizeof(uint64_t), cmp_u64_bus);

    /* Use (n-1)*percentile to avoid out-of-bounds on full arrays and to give
     * a lower-bound "nearest rank" result that works correctly for small n. */
    *out_p50 = sorted[(uint32_t)((n - 1) * 0.50)];
    *out_p99 = sorted[(uint32_t)((n - 1) * 0.99)];
}

/* ── MessageBus ───────────────────────────────────────── */

struct MessageBus {
    char name[64];

    /* Pub/Sub subscribers */
    SubEntry   subs[MSG_BUS_MAX_SUBSCRIBERS];
    atomic_int sub_count;
    pthread_mutex_t sub_mutex;   /**< 写锁：subscribe/unsubscribe 修改订阅表 + 等待在途 */
    pthread_cond_t  sub_cv;   /**< 通知 unsubscribe_ex 在途分发已结束（配合 in_flight）*/
    atomic_uint subs_seq;      /**< 订阅表 seqlock：偶数=稳定，奇数=正在写。
                                 *   分发线程无锁快照订阅表；写者在修改前后递增。
                                 *   避免 N 个分发线程在每条消息上争抢 sub_mutex。 */

    /* Zero-copy subscribers */
    ZcSubEntry zc_subs[MSG_BUS_MAX_SUBSCRIBERS];
    int        zc_sub_count;
    pthread_mutex_t zc_mutex;
    pthread_cond_t  zc_cv;   /**< unsubscribe_zero_copy 等在途回调归零 */

    /* Services */
    SvcEntry   svcs[MSG_BUS_MAX_TOPICS];
    int        svc_count;
    pthread_mutex_t svc_mutex;
    pthread_cond_t  svc_cv;  /**< unregister_service 等在途 handler 归零 */

    /* Async queue（分片） */
    RingBuffer shards[MSG_BUS_DISPATCH_THREADS];

    /* Dispatch threads（每个分片一条） */
    pthread_t  dispatch_threads[MSG_BUS_DISPATCH_THREADS];
    atomic_bool running;

    /* 每个分发线程的上下文（create 时填充，供线程函数定位自身分片） */
    MsgBusDispatchCtx dispatch_ctx[MSG_BUS_DISPATCH_THREADS];

    /* Message ID counter */
    atomic_uint_fast32_t msg_id_counter;

    /* Reply slots for req/reply */
    ReplySlot  reply_slots[MAX_PENDING_REPLIES];
    pthread_mutex_t reply_mutex;

    /* Stats */
    atomic_uint_fast64_t stat_published;
    atomic_uint_fast64_t stat_delivered;
    atomic_uint_fast64_t stat_dropped;
    atomic_uint_fast64_t stat_zc_published;
    atomic_uint_fast64_t stat_zc_delivered;

    /* ── Per-topic tracking (QoS) ──────────────────────── */
    #define BUS_MAX_TOPIC_ENTRIES 128
    struct {
        /* 名字原子化（8 字节块，同订阅表）：条目可回收复用后，无锁
         * 读者（publish 热路径查找）与回收写者并发读写 plain char[]
         * 是数据竞争 UB；原子块 + gen seqlock + pin 共同保证读者
         * 要么看到完整旧名/新名并校验通过，要么重试。 */
        atomic_uint_fast64_t topic_chunks[MSG_BUS_MAX_TOPIC_LEN / 8];
        atomic_uint gen;  /**< seqlock 代际：奇数=回收重置中，偶数=稳定 */
        atomic_int  pin;  /**< 发布路径解析后至入队前持有；回收须 pin==0 */
        bool        qos_explicit; /**< set_topic_qos 显式配置过：不回收
                                   *   （topic_mutex 下读写） */
        TopicQos   qos;
        TopicStats stats;              /**< 对外可见统计（读时合并无锁字段） */
        LatencyRing lat_ring;          /**< 兼容字段：读时合并各线程环后写入（勿在热路径直写） */
        atomic_uint_fast64_t prev_publish_us;  /**< 上一次发布时间戳（用于频率估算，无锁 CAS 更新） */
        atomic_uint pending_count;     /**< 在途预算占用：预留+排队+分发中（原子，热路径免锁） */
        atomic_uint dispatching_count; /**< 正在回调中的消息数：DROP_OLDEST 无可驱逐判定 */
        bool       active;
        /* ── 分发侧无锁累积（各分发线程原子更新，读时合并到 stats）── */
        atomic_uint_fast64_t deliver_count;       /**< 累计投递次数 */
        atomic_uint_fast64_t total_latency_us;    /**< 累计端到端延迟（算均值） */
        atomic_uint_fast64_t min_latency_us;      /**< 最小延迟 */
        atomic_uint_fast64_t max_latency_us;      /**< 最大延迟 */
        atomic_uint_fast64_t deadline_violations; /**< deadline 超时违规次数 */
        LatencyRing lat_ring_t[MSG_BUS_DISPATCH_THREADS]; /**< 每分发线程的延迟样本环，读时合并 */
        /* ── 发布侧无锁累积（各生产者线程原子更新，读时合并到 stats）──
         * 目标：发布热路径不再取全局 topic_mutex，全部改原子。 */
        atomic_uint_fast64_t pub_count;         /**< 累计发布次数 */
        atomic_uint_fast64_t last_publish_us;   /**< 最近发布时间 */
        atomic_uint_fast64_t freq_mhz;          /**< 估算发布频率，定点 1e-3 Hz（无锁） */
        atomic_uint drop_count;                 /**< 累计丢弃（含驱逐/满/过载）次数 */
        atomic_uint_fast64_t qos_packed;        /**< depth(低32)+QOS_FLAG_*(高32) 单原子：
                                                 *   分开两原子时并发 set_topic_qos 可读到
                                                 *   新 depth+旧 policy 混合配置 */
        atomic_uint_fast64_t qos_timing_packed; /**< lifespan_ms(低32)+deadline_ms(高32)
                                                 *   单原子：分发侧免锁读，与 plain qos
                                                 *   结构（topic_mutex 下读写）解耦 */
    } topic_entries[BUS_MAX_TOPIC_ENTRIES];
    atomic_int topic_count;
    atomic_ullong topic_evict_total;  /**< 累计回收次数，WARN 节流计数 */
    pthread_mutex_t topic_mutex;

    /* ── 发布热路径 topic 查找缓存（直接映射）──
     * 条目可回收复用，缓存 index 可能指向已换名的条目，故命中必须
     * 原子读名 + gen/pin 校验（topic_entry_try_pin），校验失败退回
     * 全表扫描/加锁路径，缓存只影响速度不影响正确性。
     * 槽位存 {hash, idx}：先写 idx 再 release 写 hash；读者 acquire 读 hash、
     * relaxed 读 idx，最后必须 strcmp 校验（槽位可能被并发写者换掉/哈希碰撞），
     * 校验失败退回全表扫描，正确性不依赖缓存命中。 */
    atomic_uint topic_cache_hash[BUS_TOPIC_CACHE_SLOTS];
    atomic_int  topic_cache_idx[BUS_TOPIC_CACHE_SLOTS];
    atomic_bool has_lifespan_topics;   /**< 是否任一 topic 启用 lifespan。为 false 时
                                        *   dispatch 热路径跳过 lifespan 检查，避免加锁。 */

    /* Remap table entry */
    RemapEntry remaps[BUS_MAX_REMAPS];
    int        remap_count;
    pthread_mutex_t remap_mutex;
    atomic_bool remap_active;    /**< 是否已有 remap 规则。为 false（常见）时发布
                                  *   热路径跳过 remap_mutex，直接按原 topic 路由。 */

    /* ── 生命周期状态机 ──
     * OPEN：接受 API 调用。STOPPING：destroy 已开始，新 API 一律 ERR_BUSY，
     * 已在途的 API 调用靠 api_refs 排空后才真正 teardown/free，杜绝
     * publish/request 与 destroy 并发时的 use-after-free。嵌套调用（同一
     * 线程已持有本 bus 的 API 引用，如 publish_zero_copy 内的 copy 发布）
     * 在 STOPPING 期间仍放行，保证在途操作完整收尾。 */
    atomic_int state;            /**< 0=OPEN, 1=STOPPING */
    atomic_int api_refs;         /**< 在途公开 API 调用数 */
    atomic_int teardown_claimed; /**< 并发 destroy 只有一个执行 teardown */
    pthread_mutex_t drain_mutex;
    pthread_cond_t  drain_cv;
    atomic_bool topic_table_full_warned;

    /* Message 池（复用 Message 块，免每消息 malloc/free） */
    MsgPool pool;

    /* >4KB 大消息零拷贝共享内存 Arena */
    ShmArena* arena;

    /* loan 注册表：loan_begin 发出的 ref 在此登记，loan_commit 必须
     * 与登记逐字段一致才放行。ref 是调用方拷贝，size/seq_end 都可
     * 伪造放大（可靠性席亲跑：8192 loan 改 size=1MiB 照常投递，
     * 消费者按 data_size 读出分配之外）；arena 侧 is_valid 只查
     * offset+size 不超容量，绑不住本次分配 extent。登记表是唯一
     * 权威。state: 0=空槽 1=已发出待 commit 2=commit 进行中。 */
    struct {
        ShmPayloadRef ref;
        int state;      /**< 0=空槽 1=待 commit 2=commit 中 3=begin 预留中 */
        int next_free;  /**< state==0 时的空闲链表后继，-1=链尾 */
        int hash_next;  /**< state 1/2 时的哈希链后继，-1=链尾 */
    }* loans;
    int loans_cap;
    int loans_free_head; /**< 空闲槽链表头，-1=无空闲（begin 免 O(n) 扫描） */
    /* commit/abort 按 ref 全字段哈希定位：旧实现持 loan_mutex 线性
     * 扫至多 4096 槽，满仓批量放弃 O(n^2) 且阻塞全部 loan 操作
     * （两席 R4）。桶数=上限 2 倍，链长期望 <1；槽位下标在
     * realloc 后不变，链不因扩容失效。 */
#define BUS_LOAN_HASH_BUCKETS 8192
    int loan_buckets[BUS_LOAN_HASH_BUCKETS];
    pthread_mutex_t loan_mutex;
    /* cb 帧栈 OOM 故障注入（默认 0=关）：create 时读
     * FLOW_MSG_BUS_CB_OOM_INJECT=<n>，前 n 次 bus_cb_push 模拟
     * realloc 失败。per-bus 语义与严格格式契约见 message_bus.h
     * message_bus_create 登记（R6：可靠性席 G2 注入面只在 .c 注释、
     * per-bus 重装未登记；架构席 env 解析口径不一致一并收）。 */
    atomic_int cb_oom_inject_remaining;
};

/* 分配一块 Message：优先复用池块，池空才 malloc（避免每条 64KB 分配） */
static Message* msg_alloc(MessageBus* bus) {
    Message* m = msg_pool_take(&bus->pool);
    if (!m) m = (Message*)malloc(sizeof(Message));
    if (m) m->_pool_next = NULL;
    return m;
}

/* ── 参数校验 ─────────────────────────────────────────────
 * topic/sender 超长一律拒绝，绝不截断：截断会让仅在第 64 字节后不同的
 * 两个 topic 静默碰撞、消息误投到另一个订阅者，且 unsubscribe 按全名
 * strcmp 永远找不到截断存储的条目（同 ① channel_name 的教训）。 */
static bool bus_valid_topic(const char* topic) {
    return topic && topic[0] && strlen(topic) < MSG_BUS_MAX_TOPIC_LEN;
}
static bool bus_valid_publish_topic(const char* topic) {
    /* "*" 是订阅通配符，不是可发布的字面 topic。 */
    return bus_valid_topic(topic) && strcmp(topic, "*") != 0;
}
static bool bus_valid_sender(const char* sender) {
    return !sender || strlen(sender) < MSG_BUS_MAX_SENDER_LEN;
}

/* ── API 引用计数（destroy 排空）──────────────────────────
 * 每个公开 API 入口 bus_api_enter、出口 bus_api_leave。destroy 先切
 * STOPPING 拒绝新调用，再等 api_refs 归零才 teardown：已在途的
 * publish/request/回调栈不会摸到已 free 的 bus。
 * TLS 栈记录本线程已持有的 bus：嵌套调用在 STOPPING 期间放行（在途
 * 操作完整收尾）；destroy 若在本线程 API 栈内被调用（零拷贝回调里
 * destroy）则只能标记 STOPPING 后延期，待栈 unwind 后由调用方再次
 * destroy 完成 teardown——否则等自己排空必死锁。 */
#define BUS_STATE_OPEN     0
#define BUS_STATE_STOPPING 1
/* TLS API 栈动态扩容：固定 16 层时第 17 层嵌套不入栈，destroy 查不到
 * 本线程持有引用、不延期而等自己排空自死锁，leave 还会误删外层条目
 * （两席 R1 实锤）。扩容失败时 enter 显式失败，不静默丢跟踪。 */
static _Thread_local MessageBus** tls_api_stack;
static _Thread_local int          tls_api_depth;
static _Thread_local int          tls_api_cap;

/* 回调帧栈：记录本线程正在执行的回调属于哪个槽位。反注册等待的豁免
 * 只认「自己正在跑的那个槽位」——旧实现以「本线程在任一回调/API 栈内」
 * 整体豁免，零拷贝回调里反注册另一条线程上阻塞的 plain 订阅会立即
 * 返回，调用方释放 user_data 即 UAF（可靠性席亲跑实锤）。等待条件改
 * in_flight > 本线程该槽位帧数：自己的回调不等、别人的必须等。 */
#define BUS_CB_PLAIN 0
#define BUS_CB_ZC    1
#define BUS_CB_SVC   2
typedef struct { MessageBus* bus; int kind; const void* entry; } BusCbFrame;
static _Thread_local BusCbFrame* tls_cb_stack;
static _Thread_local int         tls_cb_depth;
static _Thread_local int         tls_cb_cap;

/* Snapshot pin stack (merge wave2 01b x 02 integration fix):
 * dispatch snapshots pin every matched entry (in_flight++) BEFORE
 * invoking any callback, and release the pins only after ALL
 * callbacks return.  An unsubscribe issued from an earlier callback
 * in the same dispatch for a later (not yet invoked) or earlier
 * (already returned) snapshot entry therefore waits on a pin that
 * only this thread can release -- self-deadlock (02 choreo bus
 * switch inside a user callback hit exactly this).  The exemption
 * must count this thread's enclosing snapshot pins for the entry:
 * that is precisely this thread's contribution to in_flight (the
 * executing callback frame is a subset of its pin, so counting
 * frame+pin would over-exempt and reopen the cross-thread UAF).
 * Safety of returning early for a pending entry comes from the
 * dispatch loop re-checking active/identity before invocation:
 * an entry unsubscribed before its turn is skipped, never called
 * with freed user_data.  Slot reuse cannot resurrect it meanwhile
 * because reuse requires in_flight==0 and the pin holds it >=1. */
static _Thread_local BusCbFrame* tls_pin_stack;
static _Thread_local int         tls_pin_depth;
static _Thread_local int         tls_pin_cap;

/* TLS 动态栈须在线程退出时释放，否则每线程泄漏一份（ASAN/LSan 实锤）。
 * pthread_key 析构覆盖工作线程，atexit 覆盖主线程返回路径。 */
static void bus_tls_free_current(void) {
    free(tls_api_stack);
    free(tls_cb_stack);
    free(tls_pin_stack);
    tls_api_stack = NULL; tls_api_depth = 0; tls_api_cap = 0;
    tls_cb_stack = NULL;  tls_cb_depth = 0;  tls_cb_cap = 0;
    tls_pin_stack = NULL; tls_pin_depth = 0; tls_pin_cap = 0;
}
static void bus_tls_free_key(void* unused) {
    (void)unused;
    bus_tls_free_current();
}
static pthread_key_t  tls_cleanup_key;
static pthread_once_t tls_cleanup_once = PTHREAD_ONCE_INIT;
static bool           tls_cleanup_ok;
static void bus_tls_cleanup_init(void) {
    int rc = pthread_key_create(&tls_cleanup_key, bus_tls_free_key);
    if (rc != 0) {
        LOG_ERROR("message_bus",
                  "pthread_key_create failed (%d): TLS stacks may leak "
                  "per thread", rc);
        return;
    }
    tls_cleanup_ok = true;
    atexit(bus_tls_free_current);
}
static void bus_tls_ensure_cleanup(void) {
    pthread_once(&tls_cleanup_once, bus_tls_cleanup_init);
    if (!tls_cleanup_ok) return;
    if (!pthread_getspecific(tls_cleanup_key)) {
        int rc = pthread_setspecific(tls_cleanup_key, (void*)1);
        if (rc != 0) {
            static atomic_bool warned;
            if (!atomic_exchange(&warned, true))
                LOG_ERROR("message_bus",
                          "pthread_setspecific failed (%d): TLS stacks "
                          "may leak per thread", rc);
        }
    }
}

static bool bus_cb_push(MessageBus* bus, int kind, const void* entry) {
    /* 注入计数只在为正时 CAS 递减：恰好跳过 n 次且计数不打负
     * （旧 load+fetch_sub 双步并发边界可越过 0，架构席 R5 登记）。 */
    int inj = atomic_load(&bus->cb_oom_inject_remaining);
    while (inj > 0 &&
           !atomic_compare_exchange_weak(&bus->cb_oom_inject_remaining,
                                         &inj, inj - 1)) {
    }
    if (inj > 0) {
        LOG_ERROR("message_bus", "callback frame stack OOM "
                  "(injected): callback skipped");
        return false;
    }
    bus_tls_ensure_cleanup();
    if (tls_cb_depth == tls_cb_cap) {
        int ncap = tls_cb_cap ? tls_cb_cap * 2 : 16;
        BusCbFrame* ns = (BusCbFrame*)realloc(tls_cb_stack,
                                              (size_t)ncap * sizeof(*ns));
        if (!ns) {
            /* OOM 时绝不执行回调：帧未入栈则自注销等待条件包含自己，
             * 永久挂起。调用方据 false 跳过回调（fail-closed）。 */
            LOG_ERROR("message_bus", "callback frame stack OOM: "
                      "callback skipped");
            return false;
        }
        tls_cb_stack = ns;
        tls_cb_cap = ncap;
    }
    tls_cb_stack[tls_cb_depth++] = (BusCbFrame){ bus, kind, entry };
    return true;
}

static void bus_cb_pop(MessageBus* bus, int kind, const void* entry) {
    for (int i = tls_cb_depth - 1; i >= 0; i--) {
        if (tls_cb_stack[i].bus == bus && tls_cb_stack[i].kind == kind &&
            tls_cb_stack[i].entry == entry) {
            memmove(&tls_cb_stack[i], &tls_cb_stack[i + 1],
                    (size_t)(tls_cb_depth - i - 1) * sizeof(BusCbFrame));
            tls_cb_depth--;
            return;
        }
    }
}

/* Push one pin per snapshot entry before invoking callbacks.
 * OOM: caller must skip the whole fan-out (fail-closed) rather
 * than run callbacks whose unsubscribe could self-deadlock. */
static bool bus_snap_pin_push(MessageBus* bus, int kind,
                              const void* const* entries, int count) {
    if (count <= 0) return true;
    bus_tls_ensure_cleanup();
    if (tls_pin_depth + count > tls_pin_cap) {
        int ncap = tls_pin_cap ? tls_pin_cap : 16;
        while (ncap < tls_pin_depth + count) ncap *= 2;
        BusCbFrame* ns = (BusCbFrame*)realloc(
            tls_pin_stack, (size_t)ncap * sizeof(*ns));
        if (!ns) {
            LOG_ERROR("message_bus", "snapshot pin stack OOM: "
                      "fan-out skipped");
            return false;
        }
        tls_pin_stack = ns;
        tls_pin_cap = ncap;
    }
    for (int i = 0; i < count; i++)
        tls_pin_stack[tls_pin_depth++] = (BusCbFrame){ bus, kind, entries[i] };
    return true;
}

static void bus_snap_pin_pop(int count) {
    /* Pins nest strictly (dispatch fan-outs are stack-disciplined
     * on one thread), so pop is a plain depth rewind. */
    if (count > 0) tls_pin_depth -= count;
}

/* This thread's in_flight contribution for one entry = enclosing
 * snapshot pins.  Unsubscribe waits only for the excess, i.e.
 * other threads' pins/callbacks. */
static int bus_unsub_self_count(MessageBus* bus, int kind,
                                const void* entry) {
    int n = 0;
    for (int i = 0; i < tls_pin_depth; i++)
        if (tls_pin_stack[i].bus == bus &&
            tls_pin_stack[i].kind == kind &&
            tls_pin_stack[i].entry == entry)
            n++;
    return n;
}

static bool bus_tls_holds(MessageBus* bus) {
    for (int i = 0; i < tls_api_depth; i++)
        if (tls_api_stack[i] == bus) return true;
    return false;
}

static void bus_api_ref_drop(MessageBus* bus) {
    if (atomic_fetch_sub(&bus->api_refs, 1) == 1) {
        /* 广播必须持 drain_mutex：destroy 在锁内查 api_refs 后 cond_wait，
         * 无锁广播会落在检查与等待之间被丢失，destroy 永久挂起。 */
        pthread_mutex_lock(&bus->drain_mutex);
        pthread_cond_broadcast(&bus->drain_cv);
        pthread_mutex_unlock(&bus->drain_mutex);
    }
}

static void bus_api_leave(MessageBus* bus) {
    for (int i = tls_api_depth - 1; i >= 0; i--) {
        if (tls_api_stack[i] == bus) {
            memmove(&tls_api_stack[i], &tls_api_stack[i + 1],
                    (size_t)(tls_api_depth - i - 1) * sizeof(MessageBus*));
            tls_api_depth--;
            break;
        }
    }
    bus_api_ref_drop(bus);
}

static bool bus_api_enter(MessageBus* bus) {
    if (!bus) return false;
    bool nested = bus_tls_holds(bus);
    /* 先增引用再查状态：destroy 切 STOPPING 后等 api_refs 归零，
     * 先查后增会留窗口——查到 OPEN 后被抢占，destroy 排空完成并
     * free，本线程再增引用即摸已释放内存。先增则 destroy 必等到
     * 本次调用检查状态并退出。 */
    atomic_fetch_add(&bus->api_refs, 1);
    if (!nested && atomic_load(&bus->state) != BUS_STATE_OPEN) {
        bus_api_ref_drop(bus);   /* 未入栈：不能走 leave 误删外层条目 */
        return false;
    }
    bus_tls_ensure_cleanup();
    if (tls_api_depth == tls_api_cap) {
        int ncap = tls_api_cap ? tls_api_cap * 2 : 16;
        MessageBus** ns = (MessageBus**)realloc(tls_api_stack,
                                               (size_t)ncap * sizeof(*ns));
        if (!ns) {
            LOG_ERROR("message_bus", "TLS API stack OOM at depth %d",
                      tls_api_depth);
            bus_api_ref_drop(bus);
            return false;
        }
        tls_api_stack = ns;
        tls_api_cap = ncap;
    }
    tls_api_stack[tls_api_depth++] = bus;
    return true;
}

static bool bus_on_dispatch_thread(MessageBus* bus) {
    pthread_t self = pthread_self();
    for (int t = 0; t < MSG_BUS_DISPATCH_THREADS; t++)
        if (pthread_equal(self, bus->dispatch_threads[t])) return true;
    return false;
}

/* ── Helpers ──────────────────────────────────────────── */

static bool topic_match(const char* pattern, const char* topic) {
    if (strcmp(pattern, "*") == 0) return true;
    return strcmp(pattern, topic) == 0;
}

/* FNV-1a 32-bit：topic 查找缓存的槽位键。0 保留为"空槽"，非 0 返回。
 * 只哈希前 MSG_BUS_MAX_TOPIC_LEN-1 字节：topic_entries 里存的是**截断后**的
 * 名字，超长 topic 在旧实现中同样先截断再比较；哈希也必须用同一截断视图，
 * 否则两条前 63 字节相同的超长 topic 会得到不同槽位而反复退到全表扫描。 */
static uint32_t topic_hash(const char* s) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < MSG_BUS_MAX_TOPIC_LEN - 1 && s[i]; ++i) {
        h ^= (unsigned char)s[i];
        h *= 16777619u;
    }
    return h ? h : 1u;
}

/* topic_entries 里的名字按 MSG_BUS_MAX_TOPIC_LEN 截断存储；所有查找都必须
 * 用同一截断视图比较，否则超长 topic 在 stats/QoS 路径上会查不到条目
 * （旧实现先截断再比较，语义就是前缀相等）。名字原子块存取与订阅表
 * 同型：回收写者与无锁读者并发时，撕裂读只会得到混合名，随后被
 * gen/pin 校验或 strcmp 不匹配丢弃重试，不构成数据竞争 UB。 */
static void topic_name_store(typeof(((MessageBus*)0)->topic_entries[0])* e,
                             const char* topic) {
    char buf[MSG_BUS_MAX_TOPIC_LEN] = {0};
    size_t n = strlen(topic);
    if (n >= sizeof(buf)) n = sizeof(buf) - 1;
    memcpy(buf, topic, n);
    for (int i = 0; i < MSG_BUS_MAX_TOPIC_LEN / 8; i++) {
        uint64_t w;
        memcpy(&w, buf + i * 8, 8);
        atomic_store_explicit(&e->topic_chunks[i], w, memory_order_relaxed);
    }
}
static void topic_name_load(const typeof(((MessageBus*)0)->topic_entries[0])* e,
                            char out[MSG_BUS_MAX_TOPIC_LEN]) {
    for (int i = 0; i < MSG_BUS_MAX_TOPIC_LEN / 8; i++) {
        uint64_t w = atomic_load_explicit(
            (atomic_uint_fast64_t*)&e->topic_chunks[i], memory_order_relaxed);
        memcpy(out + i * 8, &w, 8);
    }
    out[MSG_BUS_MAX_TOPIC_LEN - 1] = '\0';
}
static inline bool topic_entry_matches(const char* stored, const char* topic) {
    return strncmp(stored, topic, MSG_BUS_MAX_TOPIC_LEN - 1) == 0;
}
static bool topic_name_matches(const typeof(((MessageBus*)0)->topic_entries[0])* e,
                               const char* topic) {
    char buf[MSG_BUS_MAX_TOPIC_LEN];
    topic_name_load(e, buf);
    return strncmp(buf, topic, MSG_BUS_MAX_TOPIC_LEN - 1) == 0;
}

/* 有界字符串拷贝：语义同 snprintf(dst, cap, "%s", src)（截断 + NUL 结尾），
 * 但省掉格式串解析。发布热路径每条消息都要拷 topic/sender。 */
static inline void copy_cstr(char* dst, size_t cap, const char* src) {
    if (cap == 0) return;
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* 按 msg_id 选分片队列（round-robin），把并发生产者+分发线程分散到互不竞争的队列上 */
static RingBuffer* shard_for(RingBuffer* shards, uint32_t msg_id) {
    return &shards[msg_id % MSG_BUS_DISPATCH_THREADS];
}

/* ── 订阅表 seqlock 写辅助 ───────────────────────────────
 * 写者（subscribe/unsubscribe/unsubscribe_ex）在 sub_mutex 下修改 subs[]/sub_count，
 * 修改前后各递增一次 subs_seq：递增到奇数=写者进行中（读者自旋），
 * 再次递增回偶数=修改完成。读者据此判断快照是否一致。 */
static void subs_write_begin(MessageBus* bus) { atomic_fetch_add(&bus->subs_seq, 1); }
static void subs_write_end(MessageBus* bus)   { atomic_fetch_add(&bus->subs_seq, 1); }

/* 重算某 topic 的活跃订阅者数并写入 topic 统计（调用方须持 sub_mutex）。
 * 从每消息热路径移到 subscribe/unsubscribe 时调用，避免分发线程扫描订阅表。 */
static void update_subscriber_count(MessageBus* bus, const char* topic) {
    int c = 0;
    int n = atomic_load(&bus->sub_count);
    for (int i = 0; i < n; i++) {
        char t[MSG_BUS_MAX_TOPIC_LEN];
        sub_topic_load(&bus->subs[i], t);
        if (atomic_load(&bus->subs[i].active) && topic_match(t, topic)) c++;
    }
    pthread_mutex_lock(&bus->topic_mutex);
    for (int i = 0; i < atomic_load(&bus->topic_count); i++)
        if (topic_name_matches(&bus->topic_entries[i], topic))
            bus->topic_entries[i].stats.subscriber_count = (uint32_t)c;
    pthread_mutex_unlock(&bus->topic_mutex);
}

/* 无锁统计某 topic 的活跃订阅者数（seqlock 读订阅表，不取 sub_mutex）。
 * 供 publish 创建 topic 条目时初始化 subscriber_count。不能复用持 sub_mutex 的
 * update_subscriber_count：publish 此时已持 topic_mutex，若再取 sub_mutex 会与
 * subscribe 的 sub_mutex→topic_mutex 构成 AB-BA 死锁。 */
static int count_active_subscribers(MessageBus* bus, const char* topic) {
    uint32_t s1;
    int c;
    for (;;) {
        s1 = atomic_load(&bus->subs_seq);
        if (s1 & 1u) {
            /* A subscribe/unsubscribe writer is active. That writer holds
             * sub_mutex and update_subscriber_count() takes topic_mutex.
             * We are called while publish holds topic_mutex, so spinning here
             * would deadlock (sub_mutex -> topic_mutex vs topic_mutex -> spin).
             * subscriber_count is advisory; return best-effort and let the
             * next subscribe/unsubscribe refresh it. */
            return 0;
        }
        c = 0;
        int n = atomic_load(&bus->sub_count);
        for (int i = 0; i < n; i++) {
            char t[MSG_BUS_MAX_TOPIC_LEN];
            sub_topic_load(&bus->subs[i], t);
            if (atomic_load(&bus->subs[i].active) && topic_match(t, topic))
                c++;
        }
        if (atomic_load(&bus->subs_seq) == s1) return c;
    }
}

/* 解析 remap：命中时把目标写入 out 并返回 out，否则返回原 topic。
 * 无 remap（常见）时热路径零加锁、零拷贝。发布三路径与 peek 共用，
 * 杜绝各写一份导致的路由口径漂移（旧 zero_copy 的 zc 匹配不走 remap、
 * copy 路径走 remap，同一消息两条路由）。 */
static const char* bus_resolve_remap(MessageBus* bus, const char* topic,
                                     char out[MSG_BUS_MAX_TOPIC_LEN]) {
    if (!atomic_load(&bus->remap_active)) return topic;
    pthread_mutex_lock(&bus->remap_mutex);
    for (int i = 0; i < bus->remap_count; i++) {
        if (bus->remaps[i].active && strcmp(bus->remaps[i].from, topic) == 0) {
            copy_cstr(out, MSG_BUS_MAX_TOPIC_LEN, bus->remaps[i].to);
            pthread_mutex_unlock(&bus->remap_mutex);
            return out;
        }
    }
    pthread_mutex_unlock(&bus->remap_mutex);
    return topic;
}

/* 条目重置/回收（调用方持 topic_mutex）：gen 置奇数封住无锁读者，
 * 重置全部计数/QoS/名字后 gen 置偶数发布。pin/gen 本身不重置：
 * 回收前已确认 pin==0，但竞态中刚 pin 的读者靠 gen 变化察觉并
 * unpin，计数配平不依赖重置。qos 非 NULL 时按显式 QoS 配置并标记
 * qos_explicit（此后不回收）；NULL 为发布路径默认 QoS。 */
static void topic_entry_reset_locked(MessageBus* bus, int ti,
                                     const char* topic,
                                     const TopicQos* qos, uint32_t qf) {
    typeof(bus->topic_entries[0])* e = &bus->topic_entries[ti];
    atomic_fetch_add_explicit(&e->gen, 1, memory_order_acq_rel);
    topic_name_store(e, topic);
    memset(&e->stats, 0, sizeof(e->stats));
    memset(&e->lat_ring, 0, sizeof(e->lat_ring));
    memset(e->lat_ring_t, 0, sizeof(e->lat_ring_t));
    memset(&e->qos, 0, sizeof(e->qos));
    if (qos) e->qos = *qos;
    else e->qos.policy = QOS_DROP_OLDEST;
    e->qos_explicit = qos != NULL;
    e->active = true;
    e->stats.subscriber_count =
        (uint32_t)count_active_subscribers(bus, topic);
    atomic_store(&e->prev_publish_us, 0);
    atomic_store(&e->pending_count, 0);
    atomic_store(&e->dispatching_count, 0);
    atomic_store(&e->deliver_count, 0);
    atomic_store(&e->total_latency_us, 0);
    atomic_store(&e->min_latency_us, 0);
    atomic_store(&e->max_latency_us, 0);
    atomic_store(&e->deadline_violations, 0);
    atomic_store(&e->pub_count, 0);
    atomic_store(&e->last_publish_us, 0);
    atomic_store(&e->freq_mhz, 0);
    atomic_store(&e->drop_count, 0);
    atomic_store(&e->qos_packed,
                 qos ? (((uint64_t)qf << 32) |
                        (qos->depth > 0 ? qos->depth : MSG_BUS_QUEUE_SIZE))
                     : (uint64_t)MSG_BUS_QUEUE_SIZE);
    atomic_store(&e->qos_timing_packed,
                 qos ? (((uint64_t)qos->deadline_ms << 32) |
                        qos->lifespan_ms)
                     : 0);
    if (qos && qos->lifespan_ms > 0)
        atomic_store(&bus->has_lifespan_topics, true);
    atomic_fetch_add_explicit(&e->gen, 1, memory_order_acq_rel);
}

/* 回收候选（调用方持 topic_mutex）：显式 QoS 条目不回收（配置不可
 * 静默丢失）；pending/dispatching 非零说明有排队/分发中消息按
 * topic_idx 引用本条目，pin 非零说明有发布者已解析未入队，均不可
 * 回收。候选间优先无订阅者、再最久未发布（LRU），统计随回收清零
 * 并在头文件明说。无候选返回 -1，调用方如实 ERR_OVERFLOW。 */
static int topic_evict_candidate_locked(MessageBus* bus) {
    int best = -1;
    int tc = atomic_load(&bus->topic_count);
    for (int i = 0; i < tc; i++) {
        typeof(bus->topic_entries[0])* e = &bus->topic_entries[i];
        if (e->qos_explicit) continue;
        if (atomic_load(&e->pending_count) != 0) continue;
        if (atomic_load(&e->dispatching_count) != 0) continue;
        if (atomic_load(&e->pin) != 0) continue;
        if (best < 0) { best = i; continue; }
        typeof(bus->topic_entries[0])* b = &bus->topic_entries[best];
        bool e_idle = e->stats.subscriber_count == 0;
        bool b_idle = b->stats.subscriber_count == 0;
        if (e_idle != b_idle) { if (e_idle) best = i; continue; }
        uint64_t e_last = atomic_load(&e->last_publish_us);
        uint64_t b_last = atomic_load(&b->last_publish_us);
        if (e_last < b_last) best = i;
    }
    return best;
}

/* 无锁解析条目并 pin：gen 偶数且名字匹配后 pin++，再校验 gen/名字
 * 未变。回收写者在 gen 奇数期重置，竞态读者要么在 pin 前看到奇数
 * 放弃，要么 pin 后看到 gen 变化 unpin 重试——绝不拿着已换名条目
 * 的索引去过 QoS 门。成功返回 true，调用方用完必须 bus_topic_unpin。 */
static bool topic_entry_try_pin(MessageBus* bus, int ti, const char* topic) {
    typeof(bus->topic_entries[0])* e = &bus->topic_entries[ti];
    unsigned g1 = atomic_load_explicit(&e->gen, memory_order_acquire);
    if (g1 & 1u) return false;
    if (!topic_name_matches(e, topic)) return false;
    atomic_fetch_add(&e->pin, 1);
    unsigned g2 = atomic_load_explicit(&e->gen, memory_order_acquire);
    if (g1 != g2 || !topic_name_matches(e, topic)) {
        atomic_fetch_sub(&e->pin, 1);
        return false;
    }
    return true;
}
static void bus_topic_unpin(MessageBus* bus, int ti) {
    if (ti >= 0) atomic_fetch_sub(&bus->topic_entries[ti].pin, 1);
}

/* 查找或创建 topic 条目，返回已 pin 的索引（调用方入队/失败后必须
 * bus_topic_unpin）；表满且无可回收条目返回 -1，发布路径据此
 * ERR_OVERFLOW 拒绝入队（旧实现无 QoS/统计照常发布报成功，depth
 * 契约对表外 topic 形同虚设；首次发生时打 ERROR 显形）。
 * 条目表上限 128 是同时在册 topic 数，不再是生命周期累计数：表满
 * 时回收最久未发布的空闲非显式 QoS 条目（名字原子化 + gen/pin
 * 校验，见上），被回收 topic 的统计清零、QoS 回默认，头文件明说。
 * 热路径先查直接映射缓存，命中必须 try_pin 校验，缓存只影响速度
 * 不影响正确性。publish/loaned/loan_commit 三路径共用本函数。 */
/* 回收 WARN 节流：churn 场景每回收一条打一行会刷爆日志，只打
 * 第 1 次与每满 1000 次（带累计数），其余静默计数。 */
static void topic_log_eviction(MessageBus* bus, const char* evicted,
                               const char* for_topic) {
    unsigned long long n =
        atomic_fetch_add(&bus->topic_evict_total, 1) + 1;
    /* 不重置 topic_table_full_warned：回收/无候选交替 churn 时重置会让
     * 表满 ERROR 反复重打（WARN 已节流，ERROR 同样只打首次）。 */
    if (n == 1 || n % 1000 == 0)
        LOG_WARN("message_bus",
                 "topic table full (%d): evicted idle topic '%s' "
                 "for '%s' (stats reset, total evictions %llu)",
                 BUS_MAX_TOPIC_ENTRIES, evicted, for_topic, n);
}

static int bus_topic_entry(MessageBus* bus, const char* resolved_topic) {
    int ti = -1;
    int tc = atomic_load_explicit(&bus->topic_count, memory_order_acquire);
    const uint32_t h = topic_hash(resolved_topic);
    const unsigned slot = h & (BUS_TOPIC_CACHE_SLOTS - 1);
    const uint32_t cache_h = atomic_load_explicit(&bus->topic_cache_hash[slot],
                                                  memory_order_acquire);
    const int cache_i = atomic_load_explicit(&bus->topic_cache_idx[slot],
                                             memory_order_relaxed);
    if (cache_h == h && cache_i >= 0 && cache_i < tc &&
        topic_entry_try_pin(bus, cache_i, resolved_topic)) {
        return cache_i;
    }
    for (int i = 0; i < tc && i < BUS_MAX_TOPIC_ENTRIES; i++) {
        if (topic_entry_try_pin(bus, i, resolved_topic)) { ti = i; break; }
    }
    if (ti >= 0) {
        atomic_store_explicit(&bus->topic_cache_idx[slot], ti,
                              memory_order_relaxed);
        atomic_store_explicit(&bus->topic_cache_hash[slot], h,
                              memory_order_release);
        return ti;
    }

    pthread_mutex_lock(&bus->topic_mutex);
    for (int i = 0; i < atomic_load(&bus->topic_count); i++) {
        if (topic_entry_try_pin(bus, i, resolved_topic)) {
            ti = i;
            break;
        }
    }
    if (ti < 0) {
        tc = atomic_load(&bus->topic_count);
        if (tc < BUS_MAX_TOPIC_ENTRIES) {
            ti = tc;
            topic_entry_reset_locked(bus, ti, resolved_topic, NULL, 0);
            atomic_store_explicit(&bus->topic_count, tc + 1,
                                  memory_order_release);
            atomic_fetch_add(&bus->topic_entries[ti].pin, 1);
        } else if ((ti = topic_evict_candidate_locked(bus)) >= 0) {
            char evicted[MSG_BUS_MAX_TOPIC_LEN];
            topic_name_load(&bus->topic_entries[ti], evicted);
            topic_entry_reset_locked(bus, ti, resolved_topic, NULL, 0);
            atomic_fetch_add(&bus->topic_entries[ti].pin, 1);
            topic_log_eviction(bus, evicted, resolved_topic);
        } else if (!atomic_exchange(&bus->topic_table_full_warned, true)) {
            LOG_ERROR("message_bus",
                      "topic table full (%d entries, none evictable): "
                      "topic '%s' publish rejected (ERR_OVERFLOW)",
                      BUS_MAX_TOPIC_ENTRIES, resolved_topic);
        }
    }
    if (ti >= 0) {
        atomic_store_explicit(&bus->topic_cache_idx[slot], ti,
                              memory_order_relaxed);
        atomic_store_explicit(&bus->topic_cache_hash[slot], h,
                              memory_order_release);
    }
    pthread_mutex_unlock(&bus->topic_mutex);
    return ti;
}

/* ── Ring buffer ops ─────────────────────────────────── */

static void rb_init(RingBuffer* rb) {
    memset(rb, 0, sizeof(*rb));
    pthread_mutex_init(&rb->mutex, NULL);
    pthread_cond_init(&rb->not_empty, NULL);
    pthread_cond_init(&rb->not_full, NULL);
}

static void rb_destroy(RingBuffer* rb) {
    /* 释放队列中残留的未消费消息，避免泄漏。loaned release 是用户回调，
     * 必须在 rb->mutex 外调用：回调里再 publish 到同一分片会自死锁。 */
    Message* residual[MSG_BUS_QUEUE_SIZE];
    uint32_t n = 0;
    pthread_mutex_lock(&rb->mutex);
    for (uint32_t i = 0; i < rb->count; i++) {
        uint32_t idx = (rb->tail + i) % MSG_BUS_QUEUE_SIZE;
        residual[n++] = rb->msgs[idx];
        rb->msgs[idx] = NULL;
    }
    rb->count = 0;
    pthread_mutex_unlock(&rb->mutex);
    for (uint32_t i = 0; i < n; i++) {
        msg_release_loaned(residual[i]);
        free(residual[i]);
    }
    pthread_mutex_destroy(&rb->mutex);
    pthread_cond_destroy(&rb->not_empty);
    pthread_cond_destroy(&rb->not_full);
}

/* Returns 0 on success, -1 if full. 仅搬 8 字节指针，不再拷贝 64KB Message。 */
static int rb_push(RingBuffer* rb, Message* msg) {
    pthread_mutex_lock(&rb->mutex);
    if (rb->count >= MSG_BUS_QUEUE_SIZE) {
        pthread_mutex_unlock(&rb->mutex);
        return ERR_OVERFLOW;
    }
    rb->msgs[rb->head] = msg;
    rb->head = (rb->head + 1) % MSG_BUS_QUEUE_SIZE;
    rb->count++;
    pthread_cond_signal(&rb->not_empty);
    pthread_mutex_unlock(&rb->mutex);
    return 0;
}

/* Evict the oldest queued message matching `topic`.
 * Caller must NOT hold rb->mutex. Returns true if one was removed.
 * O(queue length) in the worst case; acceptable for the bounded 1024-slot queue. */
static bool rb_evict_oldest_topic(RingBuffer* rb, MsgPool* pool, const char* topic) {
    bool evicted = false;
    Message* to_release = NULL;
    pthread_mutex_lock(&rb->mutex);
    /* Scan from oldest (tail) toward newest for the first topic match */
    for (uint32_t i = 0; i < rb->count; i++) {
        uint32_t idx = (rb->tail + i) % MSG_BUS_QUEUE_SIZE;
        /* 只驱逐 PUBLISH：同 topic 的 REQUEST 被驱逐会让请求方干等
         * 超时、handler 永不执行。 */
        if (rb->msgs[idx]->type == MSG_TYPE_PUBLISH &&
            topic_entry_matches(rb->msgs[idx]->topic, topic)) {
            /* 被移除的是匹配元素（原 tail+i）。移位前先捕获其指针： */
            Message* to_free = rb->msgs[idx];
            /* 把更旧的元素 [0..i-1] 向上移一位（向 idx 处的空洞靠拢），
             * 使空洞移到 tail，同时覆盖掉匹配元素。 */
            for (uint32_t j = i; j > 0; j--) {
                uint32_t dst = (rb->tail + j) % MSG_BUS_QUEUE_SIZE;
                uint32_t src = (rb->tail + j - 1) % MSG_BUS_QUEUE_SIZE;
                rb->msgs[dst] = rb->msgs[src];
            }
            /* 移位后 tail 处是 E0 的重复副本（E0 已被复制到 tail+1），
             * 只清空该槽并推进 tail，绝不能 free —— 否则会 free 掉仍在
             * tail+1 存活的指针，造成 UAF / double-free。 */
            rb->msgs[rb->tail] = NULL;
            /* loaned release 是用户回调，移出 rb->mutex 再调用（回调 publish
             * 回同一分片否则自死锁）；先摘链，解锁后释放。 */
            to_release = to_free;
            rb->tail = (rb->tail + 1) % MSG_BUS_QUEUE_SIZE;
            rb->count--;
            pthread_cond_signal(&rb->not_full);
            evicted = true;
            break;
        }
    }
    pthread_mutex_unlock(&rb->mutex);
    if (to_release) {
        msg_release_loaned(to_release);
        msg_pool_push(pool, to_release);   /* 归还池而非 free，避免 64KB 分配 */
    }
    return evicted;
}

/* QOS_DROP_OLDEST 跨分片驱逐：消息按 msg_id 分片，需在 N 个分片中找一条
 * 该 topic 的最旧消息驱逐。按序扫分片，命中即驱逐一条（保证只清理一条）。
 * publish 调用方已做 pending 计数与 drop 计数（原子），此处仅做队列级驱逐。 */
static bool rb_evict_oldest_topic_all(RingBuffer* shards, MsgPool* pool, int n,
                                      const char* topic) {
    bool evicted = false;
    for (int s = 0; s < n && !evicted; s++) {
        if (rb_evict_oldest_topic(&shards[s], pool, topic)) evicted = true;
    }
    return evicted;
}

/* ── QoS 发布门（publish/loaned/loan_commit 共用）─────────
 * 预留语义：过门即以 CAS 在 pending_count 上占一个 depth 名额，入队
 * 不再重复计数，失败路径回滚。旧实现 gate 只读 pending<depth 放行、
 * enqueue 才预增，检查与预留之间隔着 alloc+memcpy，并发发布者全部
 * 通过检查后一起入队，depth 被冲穿（两席亲跑：depth=1 接受 9 条）。
 * 调用方须先把消息备好（alloc/拷贝/arena）再过门：DROP_OLDEST 驱逐
 * 发生在门内，备消息失败不会白白驱逐旧消息；过门后入队失败由
 * bus_enqueue 回滚预留。返回 ERR_OVERFLOW=本条按 QoS 被丢弃，调用方
 * 必须把错误报给发布者，绝不 return 0 冒充发布成功。 */
static void bus_qos_drop_count(MessageBus* bus, int ti, const char* topic,
                               const char* what, uint32_t depth) {
    typeof(bus->topic_entries[0])* e = &bus->topic_entries[ti];
    uint64_t dc = atomic_fetch_add(&e->drop_count, 1) + 1;
    atomic_fetch_add(&bus->stat_dropped, 1);
    if (dc % 100 == 1)
        LOG_WARN("message_bus",
                 "topic '%s' %s depth=%u full, drop_count=%lu",
                 topic, what, depth, (unsigned long)dc);
}

/* DROP_OLDEST 驱逐一条并对账 drop 计数。pending 不递减：被驱逐
 * 消息的名额直接转移给本次发布（gate 凭此返回成功），不再释放
 * 后 CAS 重抢——重抢时名额可被其它发布者先拿走，本次发布只能
 * 再驱逐一条，一条 publish 连带驱逐多条、drop 量不可预测。
 * 入队失败时 bus_enqueue 递减 pending，与转移名额配平。 */
static bool bus_evict_oldest(MessageBus* bus, int ti, const char* topic,
                             bool transfer_slot) {
    if (ti < 0) return false;
    if (!rb_evict_oldest_topic_all(bus->shards, &bus->pool,
                                   MSG_BUS_DISPATCH_THREADS, topic))
        return false;
    typeof(bus->topic_entries[0])* e = &bus->topic_entries[ti];
    if (!transfer_slot) atomic_fetch_sub(&e->pending_count, 1);
    uint64_t dc = atomic_fetch_add(&e->drop_count, 1) + 1;
    atomic_fetch_add(&bus->stat_dropped, 1);
    if (dc % 100 == 1)
        LOG_WARN("message_bus",
                 "topic '%s' QOS_DROP_OLDEST evicted oldest, drop_count=%lu",
                 topic, (unsigned long)dc);
    return true;
}

static int bus_qos_gate(MessageBus* bus, int ti, const char* topic) {
    /* ti<0 只剩 topic 表满一种来源（发布路径已先行拒绝，此为纵深）：
     * 无条目即无 depth 契约，绝不放行冒充受 QoS 保护。 */
    if (ti < 0) return ERR_OVERFLOW;
    typeof(bus->topic_entries[0])* e = &bus->topic_entries[ti];
    int block_waits = 0;    /* BLOCK 已等待毫秒数 */
    int evict_retries = 0;  /* DROP_OLDEST 无可驱逐时的短重试 */
    for (;;) {
        uint64_t packed = atomic_load(&e->qos_packed);
        uint32_t depth = (uint32_t)packed;
        uint32_t qf    = (uint32_t)(packed >> 32);
        uint32_t pending = atomic_load(&e->pending_count);
        if (pending < depth) {
            /* CAS 预留：并发发布者只有一个能抢到最后一个名额。 */
            if (atomic_compare_exchange_weak(&e->pending_count, &pending,
                                             pending + 1))
                return 0;
            continue;
        }
        QosPolicy effective = (qf & QOS_FLAG_RELIABLE)    ? QOS_BLOCK
                            : (qf & QOS_FLAG_DROP_LATEST) ? QOS_DROP_LATEST
                            : (qf & QOS_FLAG_BLOCK)       ? QOS_BLOCK
                                                          : QOS_DROP_OLDEST;
        if (effective == QOS_DROP_LATEST) {
            bus_qos_drop_count(bus, ti, topic, "QOS_DROP_LATEST", depth);
            return ERR_OVERFLOW;
        }
        if (effective == QOS_BLOCK) {
            /* 有界等待名额释放后重新 CAS 抢占：RELIABLE 等 5s，其余 1s。
             * 超时丢弃并报错，避免消费者消失时发布者死锁或假成功。 */
            int max_waits = (qf & QOS_FLAG_RELIABLE) ? 5000 : 1000;
            if (block_waits >= max_waits) {
                bus_qos_drop_count(bus, ti, topic, "QOS_BLOCK timeout",
                                   depth);
                return ERR_OVERFLOW;
            }
            flow_pal_sleep_us(1000);
            block_waits++;
            continue;
        }
        /* QOS_DROP_OLDEST：depth 是在途硬帽（预留+排队+分发中，
         * 与 DROP_LATEST/BLOCK 同口径）。驱逐一条最旧排队消息，
         * 其名额转移给本次发布。无可驱逐时分两种：
         * - pending 全在回调中（dispatching==pending）：分发中消息
         *   无从驱逐，立即 ERR_OVERFLOW 明说，不再超额预留——旧
         *   实现超额量以并发发布者数为界无硬帽，depth=1 顺序发布
         *   实际存活 depth+分发线程数（两席亲跑实锤）。
         * - 有预留未入队者：短重试等其入队后可驱逐，仍无则
         *   ERR_OVERFLOW。 */
        /* pending>depth（depth 被调小）时驱逐只降计数不转移名额，
         * 回到循环重新判定，直到 pending<=depth 才允许转移——否则
         * 持续发布下 pending 永远停在旧 depth 之上。 */
        if (bus_evict_oldest(bus, ti, topic, pending <= depth)) {
            if (pending <= depth) return 0;
            continue;
        }
        if (atomic_load(&e->dispatching_count) >= pending ||
            ++evict_retries > 25) {
            bus_qos_drop_count(bus, ti, topic,
                               "QOS_DROP_OLDEST no evictable", depth);
            return ERR_OVERFLOW;
        }
        flow_pal_sleep_us(200);
    }
}

/* 入队并对账。pending 名额已由 bus_qos_gate 预留，此处不再预增；
 * push 失败回滚预留。成功后更新发布统计。msg 所有权：成功归队列，
 * 失败仍归调用方处置（归还池/保留 loaned 所有权）。 */
static int bus_enqueue(MessageBus* bus, Message* msg, int ti,
                       const char* topic, uint64_t msg_ts) {
    typeof(bus->topic_entries[0])* e =
        ti >= 0 ? &bus->topic_entries[ti] : NULL;
    int ret = rb_push(shard_for(bus->shards, msg->msg_id), msg);
    if (ret != 0) {
        if (e) {
            atomic_fetch_sub(&e->pending_count, 1);
            uint64_t dc = atomic_fetch_add(&e->drop_count, 1) + 1;
            if (dc % 100 == 1)
                LOG_WARN("message_bus",
                         "topic '%s' ring buffer push failed, drop_count=%lu",
                         topic, (unsigned long)dc);
        }
        atomic_fetch_add(&bus->stat_dropped, 1);
        uint64_t total = atomic_load(&bus->stat_dropped);
        if (total % 100 == 1)
            LOG_WARN("message_bus",
                     "ring buffer full (topic '%s'), total_dropped=%lu",
                     topic, (unsigned long)total);
        return ret;
    }
    atomic_fetch_add(&bus->stat_published, 1);
    if (e) {
        atomic_fetch_add(&e->pub_count, 1);
        atomic_store(&e->last_publish_us, msg_ts);
        uint64_t prev = atomic_exchange(&e->prev_publish_us, msg_ts);
        if (prev != 0 && msg_ts > prev) {
            uint64_t elapsed = msg_ts - prev;
            if (elapsed > 500) {  /* 拒绝突发/启动噪声 */
                uint64_t instant_mhz =
                    (uint64_t)(1000000000.0 / (double)elapsed);
                uint64_t cur = atomic_load(&e->freq_mhz);
                atomic_store(&e->freq_mhz,
                             cur == 0 ? instant_mhz
                                      : (cur * 8 + instant_mhz * 2) / 10);
            }
        }
    }
    return 0;
}

/* Blocks until a message is available or bus stops.
 * 返回堆分配的 Message*（所有权移交调用方，处理后须 free），无消息返回 NULL。 */
static Message* rb_pop(RingBuffer* rb, atomic_bool* running) {
    pthread_mutex_lock(&rb->mutex);
    while (rb->count == 0 && atomic_load(running)) {
        struct timespec ts;
        flow_pal_clock_gettime_realtime(&ts);
        ts.tv_nsec += 100000000LL; /* 100ms */
        if (ts.tv_nsec >= 1000000000LL) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000LL;
        }
        pthread_cond_timedwait(&rb->not_empty, &rb->mutex, &ts);
    }
    if (rb->count == 0) {
        pthread_mutex_unlock(&rb->mutex);
        return NULL;
    }
    Message* m = rb->msgs[rb->tail];
    rb->msgs[rb->tail] = NULL;
    rb->tail = (rb->tail + 1) % MSG_BUS_QUEUE_SIZE;
    rb->count--;
    pthread_mutex_unlock(&rb->mutex);
    return m;
}

/* ── Dispatch message to subscribers ─────────────────── */

static void dispatch_message(MessageBus* bus, Message* msg, int tid) {
    int delivered = 0;

    /* ── Lifespan check: drop expired messages before dispatching ──
     * 仅当任一 topic 启用 lifespan 时才进入（has_lifespan 原子标志）。绝大多数
     * 运行无 lifespan（默认 0），此路径被跳过，热路径不加 topic_mutex。
     * 命中时用 msg->topic_idx 免锁定位条目；lifespan/deadline 读
     * qos_timing_packed 单原子，不碰 plain qos 结构（与 set_topic_qos
     * 持锁写整个结构并发读是数据竞争 UB，无良性竞争一说）。 */
    typeof(bus->topic_entries[0])* entry =
        (msg->type == MSG_TYPE_PUBLISH && msg->topic_idx >= 0 &&
         msg->topic_idx < atomic_load(&bus->topic_count))
            ? &bus->topic_entries[msg->topic_idx] : NULL;
    if (entry) atomic_fetch_add(&entry->dispatching_count, 1);
    if (atomic_load(&bus->has_lifespan_topics) && entry) {
        typeof(bus->topic_entries[0])* e = entry;
        uint32_t lifespan_ms =
            (uint32_t)atomic_load(&e->qos_timing_packed);
        if (lifespan_ms > 0) {
            /* lifespan 衡量消息在队列里"真实"滞留时长，须用墙钟时间：
             * 仿真模式下 clock_now_us() 是按固定步长推进的逻辑时间。 */
            uint64_t age_ms = (clock_now_monotonic_wall_us() - msg->timestamp_us) / 1000ULL;
            if (age_ms > (uint64_t)lifespan_ms) {
                /* 良性竞争：drop_count 为低频监控计数，lifespan 过期罕见。
                 * 计入原子 drop_count 而非 stats.drop_count——get_topic_stats 经
                 * merge_topic_stats 读的是原子字段，二者必须一致才可见。 */
                uint64_t dc = atomic_fetch_add(&e->drop_count, 1) + 1;
                atomic_fetch_add(&bus->stat_dropped, 1);
                if (dc % 100 == 1) {
                    LOG_WARN("message_bus", "topic '%s' lifespan expired (%lu ms > %d ms), drop_count=%lu",
                             msg->topic, (unsigned long)age_ms, lifespan_ms,
                             (unsigned long)dc);
                }
                atomic_fetch_sub(&e->pending_count, 1);
                atomic_fetch_sub(&e->dispatching_count, 1);
                return; /* message expired — skip dispatch entirely */
            }
        }
    }

    /* Snapshot matching subscribers under lock to avoid holding lock during callbacks.
     * This prevents deadlock when a callback calls subscribe/unsubscribe on the bus.
     * Stack allocation is safe: MSG_BUS_MAX_SUBSCRIBERS is 32 (256 bytes max).
     *
     * in_flight 引用计数：快照时 +1，回调返回后 -1。unsubscribe_ex 会等到
     * in_flight 归零才放行，从而保证回调期间 user_data（如协程 awaitable）
     * 不会被析构释放——杜绝"快照后、回调前 awaitable 被销毁"的 UAF。 */
    typedef struct { MessageCallback cb; void* ud; SubEntry* src; } CbSnap;
    CbSnap snap[MSG_BUS_MAX_SUBSCRIBERS];

    /* 无锁快照订阅表（seqlock + 原子 in_flight），避免 N 个分发线程在每条
     * 消息上争抢 sub_mutex。写者（subscribe/unsubscribe）在 sub_mutex 下修改
     * subs[] 并递增 subs_seq；读者循环：
     *   读 seq（奇数=写者进行中则自旋）→ 快照匹配订阅并原子 in_flight++ →
     *   重读 seq 校验未变，变了则回滚已增 in_flight 并重试。
     * in_flight++ 必须落在 seqlock 临界区内：保证 unsubscribe_ex 将 active 置
     * false 之后、等待 in_flight 归零之前，读者要么重试看到非 active、要么已持
     * in_flight 引用，从而杜绝"快照后、回调前 awaitable 被销毁"的 UAF。 */
    int snap_count;
retry_snapshot:
    snap_count = 0;
    uint32_t s1;
    while ((s1 = atomic_load(&bus->subs_seq)) & 1u) { /* 写者进行中，自旋 */ }
    int sub_n = atomic_load(&bus->sub_count);
    for (int i = 0; i < sub_n; i++) {
        SubEntry* s = &bus->subs[i];
        if (!atomic_load(&s->active)) continue;
        char t[MSG_BUS_MAX_TOPIC_LEN];
        sub_topic_load(s, t);
        if (topic_match(t, msg->topic)) {
            atomic_fetch_add(&s->in_flight, 1);
            snap[snap_count++] = (CbSnap){
                atomic_load(&s->callback), atomic_load(&s->user_data), s };
        }
    }
    if (atomic_load(&bus->subs_seq) != s1) {
        /* 快照期间写者插入：回滚已增加的 in_flight 并广播——unsubscribe
         * 可能正等这个计数归零，回滚不广播就是丢失唤醒永久挂起
         * （ASAN 下 subscribe/unsubscribe 竞态测试实锤）。 */
        for (int i = 0; i < snap_count; i++)
            atomic_fetch_sub(&snap[i].src->in_flight, 1);
        if (snap_count > 0) {
            pthread_mutex_lock(&bus->sub_mutex);
            pthread_cond_broadcast(&bus->sub_cv);
            pthread_mutex_unlock(&bus->sub_mutex);
        }
        goto retry_snapshot;
    }
    /* 2026-07-31 断流诊断：control/cmd 每 200 条打印一次订阅者画像——
     * 确认 dispatch 是否分发给 flowsim（回调指针对比）。多分发线程并发，
     * 用原子计数避免数据竞争。 */
    if (msg->type == MSG_TYPE_PUBLISH &&
        strcmp(msg->topic, "control/cmd") == 0) {
        static atomic_uint_fast64_t s_cmd_diag = 0;
        uint64_t n = atomic_fetch_add(&s_cmd_diag, 1) + 1;
        if (n % 200 == 1) {
            char who[128] = "";
            for (int i = 0; i < snap_count && i < 6; i++) {
                char tmp[24];
                snprintf(tmp, sizeof tmp, " %s%p", i > 0 ? "," : "",
                         (void*)snap[i].cb);
                strncat(who, tmp, sizeof who - strlen(who) - 1);
            }
            LOG_WARN("message_bus", "[CMD_DIAG] control/cmd dispatch #%llu: "
                     "%d subscribers (cb:%s)", (unsigned long long)n,
                     snap_count, who);
        }
    }

    /* The zero-copy ring can wrap while a message waits in a busy queue.
     * Resolve validity once before fan-out; consumers then see NULL from
     * message_bus_message_data() instead of reading overwritten bytes. */
    if (msg->payload_kind == MSG_PAYLOAD_SHM_REF &&
        (!bus->arena || !shm_arena_is_valid(bus->arena, &msg->shm_ref))) {
        msg->_shm_ptr = NULL;
    }

    const void* pin_entries[MSG_BUS_MAX_SUBSCRIBERS];
    for (int i = 0; i < snap_count; i++) pin_entries[i] = snap[i].src;
    bool pins_ok = bus_snap_pin_push(bus, BUS_CB_PLAIN, pin_entries,
                                     snap_count);
    if (!pins_ok && snap_count > 0) {
        atomic_fetch_add(&bus->stat_dropped, (uint64_t)snap_count);
        if (entry) atomic_fetch_add(&entry->drop_count,
                                     (uint64_t)snap_count);
    }
    for (int i = 0; pins_ok && i < snap_count; i++) {
        /* Unsubscribed before its turn (e.g. by an earlier callback
         * in this same dispatch): skip, never invoke.  Identity
         * check guards against any future slot-reuse change; today
         * reuse is already blocked by this snapshot's pin. */
        if (!atomic_load(&snap[i].src->active) ||
            atomic_load(&snap[i].src->callback) != snap[i].cb ||
            atomic_load(&snap[i].src->user_data) != snap[i].ud)
            continue;
        if (!bus_cb_push(bus, BUS_CB_PLAIN, snap[i].src)) {
            /* OOM 跳过记账与 QoS 丢弃同口径：全局+topic 两账都记，
             * 只记全局时 topic drop_count 与实际丢弃对不上。 */
            atomic_fetch_add(&bus->stat_dropped, 1);
            if (entry) atomic_fetch_add(&entry->drop_count, 1);
            continue;
        }
        snap[i].cb(msg, snap[i].ud);
        bus_cb_pop(bus, BUS_CB_PLAIN, snap[i].src);
        atomic_fetch_add(&bus->stat_delivered, 1);
        delivered++;
    }

    /* 回调全部返回后原子扣减在途计数，并唤醒可能在 unsubscribe 中等待的
     * 线程。广播必须持 sub_mutex：等待者在锁内检查 in_flight 后 cond_wait，
     * 无锁广播可落在检查与等待之间被丢失，等待者永久挂起（旧实现注释
     * 声称条件重查可兜住，实则重查只在被唤醒后发生）。 */
    for (int i = 0; i < snap_count; i++)
        atomic_fetch_sub(&snap[i].src->in_flight, 1);
    if (snap_count > 0) {
        pthread_mutex_lock(&bus->sub_mutex);
        pthread_cond_broadcast(&bus->sub_cv);
        pthread_mutex_unlock(&bus->sub_mutex);
    }
    if (pins_ok) bus_snap_pin_pop(snap_count);

    /* Per-topic tracking: decrement in-flight count + update delivery stats.
     * 全部改为无锁：pending_count 与各计数原子，latency 样本推入当前分发线程
     * 自己的环（lat_ring_t[tid]），读时再合并——避免 N 个分发线程争抢 topic_mutex。 */
    if (entry) {
        typeof(bus->topic_entries[0])* e = entry;
        /* 记账必须在 pending/dispatching 递减之前完成：回收候选判定只看
         * 这两个计数与 pin，递减后再记账，条目可被回收重置（memset
         * lat_ring/stats），旧 topic 的投递/延迟/deadline 记账落进新
         * topic，lat_ring_push 与 memset 还是 plain 数据竞争。递减是
         * 本条目最后一次触碰（lifespan 丢弃路径同口径）。 */
        if (delivered > 0) {
            atomic_fetch_add(&e->deliver_count, (uint64_t)delivered);
            /* 延迟用墙钟单调时间，避免仿真模式下逻辑时钟按固定步长推进失真。 */
            uint64_t now = clock_now_monotonic_wall_us();
            uint64_t lat = now - msg->timestamp_us;
            atomic_fetch_add(&e->total_latency_us, lat);
            /* min/max：CAS 更新（监控级，竞态仅轻微影响统计值） */
            uint64_t mn = atomic_load(&e->min_latency_us);
            while (mn == 0 || lat < mn) {
                if (atomic_compare_exchange_weak(&e->min_latency_us, &mn, lat)) break;
            }
            uint64_t mx = atomic_load(&e->max_latency_us);
            while (lat > mx) {
                if (atomic_compare_exchange_weak(&e->max_latency_us, &mx, lat)) break;
            }
            /* 推入当前分发线程自己的延迟样本环（无竞争） */
            lat_ring_push(&e->lat_ring_t[tid], lat);

            /* Deadline violation: end-to-end dispatch latency exceeded deadline_ms */
            uint32_t deadline_ms =
                (uint32_t)(atomic_load(&e->qos_timing_packed) >> 32);
            if (deadline_ms > 0 && lat > (uint64_t)deadline_ms * 1000ULL)
                atomic_fetch_add(&e->deadline_violations, 1);
        }
        /* Message left the queue — free one slot of in-flight budget */
        atomic_fetch_sub(&e->pending_count, 1);
        atomic_fetch_sub(&e->dispatching_count, 1);
    }

    /* Handle reply if this is a REPLY message */
    if (msg->type == MSG_TYPE_REPLY) {
        for (int i = 0; i < MAX_PENDING_REPLIES; i++) {
            ReplySlot* slot = &bus->reply_slots[i];
            pthread_mutex_lock(&slot->mutex);
            if (slot->req_id == msg->msg_id && !slot->done && !slot->aborted) {
                message_bus_copy_message(&slot->reply, msg);
                slot->error = 0;
                slot->done  = true;
                pthread_cond_signal(&slot->cond);
                pthread_mutex_unlock(&slot->mutex);
                break;
            }
            pthread_mutex_unlock(&slot->mutex);
        }
    }
}

/* 把 req/reply 结果交付给等待者。error!=0 时 reply 内容无效，等待者
 * 以该错误码返回（无服务、handler 产出非法 reply 都走这里显形，
 * 不让请求方干等超时或拿到垃圾数据冒充成功）。 */
static void bus_deliver_reply(MessageBus* bus, uint32_t req_id,
                              const Message* reply, int error) {
    for (int i = 0; i < MAX_PENDING_REPLIES; i++) {
        ReplySlot* slot = &bus->reply_slots[i];
        pthread_mutex_lock(&slot->mutex);
        if (slot->req_id == req_id && !slot->done && !slot->aborted) {
            if (error == 0 && reply) slot->reply = *reply;
            slot->error = error;
            slot->done  = true;
            pthread_cond_signal(&slot->cond);
            pthread_mutex_unlock(&slot->mutex);
            return;
        }
        pthread_mutex_unlock(&slot->mutex);
    }
}

/* ── Dispatch thread ─────────────────────────────────── */

static void* dispatch_thread_fn(void* arg) {
    /* 每个分发线程独占一个分片队列，无跨分片锁竞争 */
    MsgBusDispatchCtx* dc = (MsgBusDispatchCtx*)arg;
    MessageBus* bus = dc->bus;
    int tid = dc->tid;

    while (atomic_load(&bus->running)) {
        /* Pass the live atomic flag (not a stale snapshot) so a shutdown
         * request during the blocking wait is observed immediately. */
        Message* msg = rb_pop(dc->shard, &bus->running);
        if (!msg) continue;

        if (msg->type == MSG_TYPE_REQUEST) {
            /* 快照 handler 后在 svc_mutex 外执行：旧实现持锁调用 handler，
             * handler 里 register/unregister_service 自死锁、慢 handler
             * 阻塞全部服务注册与其它分片的 REQUEST 分发。in_flight 保证
             * unregister_service 等 handler 返回后才放行 user_data。 */
            SvcEntry* found = NULL;
            ServiceHandler handler = NULL;
            void* handler_ud = NULL;
            pthread_mutex_lock(&bus->svc_mutex);
            for (int i = 0; i < bus->svc_count; i++) {
                if (bus->svcs[i].active &&
                    strcmp(bus->svcs[i].topic, msg->topic) == 0) {
                    found = &bus->svcs[i];
                    handler = found->handler;
                    handler_ud = found->user_data;
                    atomic_fetch_add(&found->in_flight, 1);
                    break;
                }
            }
            pthread_mutex_unlock(&bus->svc_mutex);

            if (!found) {
                /* 无服务立即报错，不让请求方干等满超时才知道。 */
                bus_deliver_reply(bus, msg->msg_id, NULL, ERR_NOT_FOUND);
            } else {
                Message reply;
                memset(&reply, 0, sizeof(reply));
                copy_cstr(reply.topic, MSG_BUS_MAX_TOPIC_LEN, msg->topic);
                reply.msg_id    = msg->msg_id;
                reply.type      = MSG_TYPE_REPLY;
                reply.topic_idx = -1;
                reply.timestamp_us = clock_now_monotonic_wall_us();
                const void* svc_pin = found;
                bool svc_pinned = bus_snap_pin_push(bus, BUS_CB_SVC,
                                                    &svc_pin, 1);
                if (svc_pinned && bus_cb_push(bus, BUS_CB_SVC, found)) {
                    handler(msg, &reply, handler_ud);
                    bus_cb_pop(bus, BUS_CB_SVC, found);
                } else {
                    /* 帧栈 OOM：不执行 handler，下方 reply 校验以
                     * data_size=0 放行会冒充空回复，改显式内部错误。 */
                    reply.data_size = MSG_INLINE_MAX_SIZE + 1;
                }
                /* handler 可把 sender 填满 64 字节无 NUL：请求方按 C
                 * 字符串读会越界，强制终止（身份字段回正同族）。 */
                reply.sender[MSG_BUS_MAX_SENDER_LEN - 1] = '\0';
                /* handler 只能填 payload：身份字段强制回正，data_size
                 * 超出内联容量或 payload_kind 非 INLINE 视为 handler
                 * 产出非法——报错而非把越界长度交给请求方读出 data[]。 */
                copy_cstr(reply.topic, MSG_BUS_MAX_TOPIC_LEN, msg->topic);
                reply.msg_id = msg->msg_id;
                reply.type   = MSG_TYPE_REPLY;
                if (reply.data_size > MSG_INLINE_MAX_SIZE ||
                    reply.payload_kind != MSG_PAYLOAD_INLINE) {
                    LOG_ERROR("message_bus",
                              "service '%s' produced invalid reply "
                              "(data_size=%u payload_kind=%u)",
                              msg->topic, reply.data_size,
                              (unsigned)reply.payload_kind);
                    bus_deliver_reply(bus, msg->msg_id, NULL, ERR_INTERNAL);
                } else {
                    reply._shm_ptr = NULL;
                    reply._loaned_data = NULL;
                    reply._loaned_release = NULL;
                    reply._loaned_release_ctx = NULL;
                    reply._pool_next = NULL;
                    bus_deliver_reply(bus, msg->msg_id, &reply, 0);
                }
                atomic_fetch_sub(&found->in_flight, 1);
                pthread_mutex_lock(&bus->svc_mutex);
                pthread_cond_broadcast(&bus->svc_cv);
                pthread_mutex_unlock(&bus->svc_mutex);
                if (svc_pinned) bus_snap_pin_pop(1);
            }
            msg_pool_push(&bus->pool, msg);
        } else {
            dispatch_message(bus, msg, tid);
            msg_release_loaned(msg);
            msg_pool_push(&bus->pool, msg);
        }
    }
    return NULL;
}

/* ── Lifecycle ────────────────────────────────────────── */

/* 释放全部资源（分发线程须已 join 或从未启动）。队列残留消息在此丢弃，
 * loaned release 照常调用——destroy 不保证排空队列投递，只保证不泄漏
 * 所有权、不摸已释放内存。 */
static void bus_teardown(MessageBus* bus) {
    for (int i = 0; i < MSG_BUS_DISPATCH_THREADS; i++)
        rb_destroy(&bus->shards[i]);
    pthread_mutex_destroy(&bus->sub_mutex);
    pthread_cond_destroy(&bus->sub_cv);
    pthread_mutex_destroy(&bus->zc_mutex);
    pthread_cond_destroy(&bus->zc_cv);
    pthread_mutex_destroy(&bus->svc_mutex);
    pthread_cond_destroy(&bus->svc_cv);
    pthread_mutex_destroy(&bus->reply_mutex);
    pthread_mutex_destroy(&bus->topic_mutex);
    pthread_mutex_destroy(&bus->remap_mutex);
    pthread_mutex_destroy(&bus->drain_mutex);
    pthread_cond_destroy(&bus->drain_cv);

    for (int i = 0; i < MAX_PENDING_REPLIES; i++) {
        pthread_mutex_destroy(&bus->reply_slots[i].mutex);
        pthread_cond_destroy(&bus->reply_slots[i].cond);
    }

    Message* pm = bus->pool.head;
    while (pm) {
        Message* next = pm->_pool_next;
        free(pm);
        pm = next;
    }
    pthread_mutex_destroy(&bus->pool.mutex);
    if (bus->arena) {
        shm_arena_destroy(bus->arena, true);
        bus->arena = NULL;
    }
    free(bus->loans);
    pthread_mutex_destroy(&bus->loan_mutex);
    free(bus);
}

MessageBus* message_bus_create(const char* bus_name) {
    MessageBus* bus = (MessageBus*)calloc(1, sizeof(MessageBus));
    if (!bus) return NULL;

    if (bus_name)
        snprintf(bus->name, sizeof(bus->name), "%s", bus_name);

    for (int i = 0; i < MSG_BUS_DISPATCH_THREADS; i++)
        rb_init(&bus->shards[i]);
    pthread_mutex_init(&bus->sub_mutex, NULL);
    pthread_cond_init(&bus->sub_cv, NULL);
    atomic_init(&bus->subs_seq, 0);
    atomic_init(&bus->sub_count, 0);
    pthread_mutex_init(&bus->loan_mutex, NULL);
    bus->loans_free_head = -1;
    for (int i = 0; i < BUS_LOAN_HASH_BUCKETS; i++)
        bus->loan_buckets[i] = -1;
    atomic_init(&bus->cb_oom_inject_remaining, 0);
    {
        const char* inj = getenv("FLOW_MSG_BUS_CB_OOM_INJECT");
        if (inj && inj[0]) {
            /* 严格纯数字 1..1000000：strtol 会吃前导空白与 '+' 号，
             * 与仓内其它 env 全拒口径分叉（架构席 R5），逐字符校验。 */
            long n = 0;
            bool ok = true;
            for (const char* p = inj; *p; p++) {
                if (*p < '0' || *p > '9') { ok = false; break; }
                if (n <= 1000000) n = n * 10 + (*p - '0');
            }
            if (ok && n > 0 && n <= 1000000) {
                atomic_store(&bus->cb_oom_inject_remaining, (int)n);
                LOG_WARN("message_bus",
                         "FLOW_MSG_BUS_CB_OOM_INJECT=%ld: first %ld "
                         "callback frame pushes will fail (fault "
                         "injection)", n, n);
            } else {
                LOG_ERROR("message_bus",
                          "FLOW_MSG_BUS_CB_OOM_INJECT='%s' invalid: "
                          "injection disabled", inj);
            }
        }
    }
    pthread_mutex_init(&bus->zc_mutex, NULL);
    pthread_cond_init(&bus->zc_cv, NULL);
    pthread_mutex_init(&bus->svc_mutex, NULL);
    pthread_cond_init(&bus->svc_cv, NULL);
    pthread_mutex_init(&bus->reply_mutex, NULL);
    atomic_init(&bus->state, BUS_STATE_OPEN);
    atomic_init(&bus->api_refs, 0);
    atomic_init(&bus->teardown_claimed, 0);
    pthread_mutex_init(&bus->drain_mutex, NULL);
    pthread_cond_init(&bus->drain_cv, NULL);
    atomic_init(&bus->topic_table_full_warned, false);

    for (int i = 0; i < MAX_PENDING_REPLIES; i++) {
        pthread_mutex_init(&bus->reply_slots[i].mutex, NULL);
        pthread_cond_init(&bus->reply_slots[i].cond, NULL);
    }

    atomic_init(&bus->msg_id_counter, 1);
    atomic_init(&bus->stat_published, 0);
    atomic_init(&bus->stat_delivered, 0);
    atomic_init(&bus->stat_dropped, 0);
    atomic_init(&bus->stat_zc_published, 0);
    atomic_init(&bus->stat_zc_delivered, 0);
    pthread_mutex_init(&bus->topic_mutex, NULL);
    atomic_init(&bus->has_lifespan_topics, false);
    pthread_mutex_init(&bus->remap_mutex, NULL);
    atomic_init(&bus->remap_active, false);
    pthread_mutex_init(&bus->pool.mutex, NULL);
    bus->pool.head = NULL;
    bus->pool.count = 0;
    bus->arena = shm_arena_create_auto(1u, SHM_ARENA_DEFAULT_CAPACITY);
#if !defined(_WIN32)
    if (!bus->arena)
        LOG_ERROR("message_bus",
                  "shm arena unavailable: payloads >%u bytes will fail",
                  (unsigned)MSG_INLINE_MAX_SIZE);
#endif

    atomic_store(&bus->running, true);
    for (int i = 0; i < MSG_BUS_DISPATCH_THREADS; i++) {
        bus->dispatch_ctx[i].bus   = bus;
        bus->dispatch_ctx[i].shard = &bus->shards[i];
        bus->dispatch_ctx[i].tid   = i;
        if (pthread_create(&bus->dispatch_threads[i], NULL,
                           dispatch_thread_fn, &bus->dispatch_ctx[i]) != 0) {
            atomic_store(&bus->running, false);
            /* 唤醒已启动的线程，避免 destroy 时 join 卡住 */
            for (int j = 0; j < i; j++) {
                pthread_mutex_lock(&bus->shards[j].mutex);
                pthread_cond_broadcast(&bus->shards[j].not_empty);
                pthread_mutex_unlock(&bus->shards[j].mutex);
            }
            for (int j = 0; j < i; j++) pthread_join(bus->dispatch_threads[j], NULL);
            bus_teardown(bus);  /* 不只 free(bus)：mutex/arena/队列一并释放 */
            return NULL;
        }
    }
    return bus;
}

void message_bus_destroy(MessageBus* bus) {
    if (!bus) return;

    /* 先切 STOPPING 拒绝新 API，再唤醒 req/reply 等待者（以 ERR_BUSY
     * 返回，旧实现 destroy 后等待者摸已销毁的 condvar 或永等）。 */
    atomic_store(&bus->state, BUS_STATE_STOPPING);
    for (int i = 0; i < MAX_PENDING_REPLIES; i++) {
        ReplySlot* slot = &bus->reply_slots[i];
        pthread_mutex_lock(&slot->mutex);
        if (slot->req_id != 0 && !slot->done) {
            slot->aborted = true;
            pthread_cond_broadcast(&slot->cond);
        }
        pthread_mutex_unlock(&slot->mutex);
    }

    /* 在分发回调或本 bus 的 API 栈（如零拷贝回调）内 destroy 无法同步
     * 完成：等自己排空/join 自己必死锁。此时只标记 STOPPING 并延期，
     * 调用方须在回调/API 返回后再次 destroy 完成 teardown。 */
    if (bus_tls_holds(bus) || bus_on_dispatch_thread(bus)) {
        LOG_ERROR("message_bus",
                  "destroy called from bus callback/API stack: deferred, "
                  "call message_bus_destroy again after it returns");
        return;
    }
    /* 并发 destroy 只有一个执行 teardown；其余立即返回且不得再用 bus
     * （与 free 同口径，重复 destroy 本身是调用方错误）。延期 destroy
     * 未 claim，故顺序的第二次 destroy 能正常完成。 */
    if (atomic_exchange(&bus->teardown_claimed, 1) != 0) return;

    /* 等在途 API 排空（分发线程仍在运行：在途 publish 能正常入队投递、
     * unsubscribe 能等到回调返回、QoS BLOCK 能等 pending 排空）。 */
    pthread_mutex_lock(&bus->drain_mutex);
    while (atomic_load(&bus->api_refs) > 0) {
        struct timespec ts;
        flow_pal_clock_gettime_realtime(&ts);
        ts.tv_sec += 5;
        if (pthread_cond_timedwait(&bus->drain_cv, &bus->drain_mutex,
                                   &ts) != 0 &&
            atomic_load(&bus->api_refs) > 0)
            LOG_WARN("message_bus",
                     "destroy '%s' waiting for %d in-flight API call(s)",
                     bus->name, atomic_load(&bus->api_refs));
    }
    pthread_mutex_unlock(&bus->drain_mutex);

    atomic_store(&bus->running, false);
    for (int i = 0; i < MSG_BUS_DISPATCH_THREADS; i++) {
        pthread_mutex_lock(&bus->shards[i].mutex);
        pthread_cond_broadcast(&bus->shards[i].not_empty);
        pthread_mutex_unlock(&bus->shards[i].mutex);
    }
    for (int i = 0; i < MSG_BUS_DISPATCH_THREADS; i++)
        pthread_join(bus->dispatch_threads[i], NULL);

    bus_teardown(bus);
}

/* ── Pub/Sub ─────────────────────────────────────────── */

int message_bus_publish(MessageBus* bus, const char* topic, const char* sender,
                        const void* data, uint32_t size) {
    return message_bus_publish_typed(bus, topic, sender, NULL, data, size);
}

/* already_resolved=true 时 topic 已过 remap（zero_copy 路径），不再二次解析。 */
/* pinned_ti >= 0：调用方已 pin 该条目并持有到本函数返回（zero_copy
 * 跨回调持有），本函数不重新解析、不 unpin；-1 时自行解析并 unpin。 */
static int publish_typed_impl(MessageBus* bus, const char* topic,
                              const char* sender, const char* type_name,
                              const void* data, uint32_t size,
                              bool already_resolved, int pinned_ti) {
    if (!bus || !bus_valid_publish_topic(topic) || !bus_valid_sender(sender))
        return ERR_INVALID_PARAM;
    if (size > MSG_ARENA_MAX_PAYLOAD_SIZE) return ERR_OVERFLOW;
    if (!data && size > 0) return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;

    /* 类型化发布声明了 type_name 就必须查到：未知类型静默退化为无类型
     * 发布是假成功（订阅端类型判别被绕过且发布方无从知晓）。 */
    uint32_t msg_type_id = 0, msg_schema_hash = 0;
    uint8_t  msg_schema_ver = 0;
    if (type_name) {
        const TypeRegistryEntry* type_entry =
            serializer_lookup_by_name(type_name);
        if (!type_entry) {
            LOG_ERROR("message_bus",
                      "publish_typed: unknown type_name '%s'", type_name);
            bus_api_leave(bus);
            return ERR_NOT_FOUND;
        }
        msg_type_id     = type_entry->type_id;
        msg_schema_hash = type_entry->schema_hash;
        msg_schema_ver  = type_entry->schema_version;
    }

    char remapped_topic[MSG_BUS_MAX_TOPIC_LEN];
    const char* resolved_topic = already_resolved
        ? topic : bus_resolve_remap(bus, topic, remapped_topic);
    int ti = pinned_ti >= 0 ? pinned_ti
                            : bus_topic_entry(bus, resolved_topic);
    if (ti < 0) {   /* topic 表满：拒绝入队，不无 QoS 照常发布 */
        bus_api_leave(bus);
        return ERR_OVERFLOW;
    }

    /* 先备消息再过 QoS 门：门内 CAS 预留 pending 名额并驱逐，alloc/
     * arena 失败不占用名额、不白驱逐旧消息。 */
    Message* msg = msg_alloc(bus);
    if (!msg) {
        if (pinned_ti < 0) bus_topic_unpin(bus, ti);
        bus_api_leave(bus);
        return ERR_NOMEM;
    }
    uint64_t msg_ts = clock_now_monotonic_wall_us();
    copy_cstr(msg->topic, MSG_BUS_MAX_TOPIC_LEN, resolved_topic);
    /* sender 为 NULL 必须清零：池复用的 Message 会残留上一条的 sender，
     * 不清则本条消息冒充上一个发送者身份。 */
    if (sender) copy_cstr(msg->sender, MSG_BUS_MAX_SENDER_LEN, sender);
    else msg->sender[0] = '\0';
    msg->msg_id         = atomic_fetch_add(&bus->msg_id_counter, 1);
    msg->type           = MSG_TYPE_PUBLISH;
    msg->timestamp_us   = msg_ts;
    msg->topic_idx      = ti;
    msg->data_size      = size;
    msg->type_id        = msg_type_id;
    msg->schema_hash    = msg_schema_hash;
    msg->schema_version = msg_schema_ver;
    msg->endian_marker  = serializer_endian_marker();
    memset(&msg->shm_ref, 0, sizeof(msg->shm_ref));
    msg->_shm_ptr = NULL;
    msg->_loaned_data = NULL;
    msg->_loaned_release = NULL;
    msg->_loaned_release_ctx = NULL;
    if (size == 0) {
        msg->payload_kind = MSG_PAYLOAD_INLINE;
    } else if (size <= MSG_INLINE_MAX_SIZE) {
        msg->payload_kind = MSG_PAYLOAD_INLINE;
        memcpy(msg->data, data, size);
    } else {
        void* arena_ptr = NULL;
        ShmPayloadRef ref;
        if (!bus->arena ||
            shm_arena_alloc(bus->arena, size, 8u, &ref, &arena_ptr) != 0) {
            msg_pool_push(&bus->pool, msg);
            if (pinned_ti < 0) bus_topic_unpin(bus, ti);
            bus_api_leave(bus);
            return ERR_OVERFLOW;
        }
        memcpy(arena_ptr, data, size);
        msg->payload_kind = MSG_PAYLOAD_SHM_REF;
        msg->shm_ref = ref;
        msg->_shm_ptr = (const uint8_t*)arena_ptr;
    }

    int gate = bus_qos_gate(bus, ti, resolved_topic);
    if (gate != 0) {
        msg_pool_push(&bus->pool, msg);
        if (pinned_ti < 0) bus_topic_unpin(bus, ti);
        bus_api_leave(bus);
        return gate;   /* QoS 丢弃如实报错，不冒充发布成功 */
    }
    int ret = bus_enqueue(bus, msg, ti, resolved_topic, msg_ts);
    if (ret != 0) msg_pool_push(&bus->pool, msg);
    if (pinned_ti < 0) bus_topic_unpin(bus, ti);  /* 入队后 pending 保护条目不被回收 */
    bus_api_leave(bus);
    return ret;
}

int message_bus_publish_typed(MessageBus* bus, const char* topic,
                              const char* sender, const char* type_name,
                              const void* data, uint32_t size) {
    return publish_typed_impl(bus, topic, sender, type_name, data, size,
                              false, -1);
}

int message_bus_publish_loaned(MessageBus* bus, const char* topic,
                               const char* sender, void* data, uint32_t size,
                               void (*release_fn)(void*, void*),
                               void* release_user_data) {
    if (!bus || !bus_valid_publish_topic(topic) || !bus_valid_sender(sender) ||
        !data || size == 0 || !release_fn)
        return ERR_INVALID_PARAM;
    if (size > MSG_ARENA_MAX_PAYLOAD_SIZE) return ERR_OVERFLOW;
    if (!bus_api_enter(bus)) return ERR_BUSY;

    char remapped_topic[MSG_BUS_MAX_TOPIC_LEN];
    const char* resolved_topic =
        bus_resolve_remap(bus, topic, remapped_topic);
    int ti = bus_topic_entry(bus, resolved_topic);
    if (ti < 0) {   /* topic 表满拒绝；所有权仍归调用方，不 release */
        bus_api_leave(bus);
        return ERR_OVERFLOW;
    }

    Message* msg = msg_alloc(bus);
    if (!msg) {
        bus_topic_unpin(bus, ti);
        bus_api_leave(bus);
        return ERR_NOMEM;
    }
    uint64_t msg_ts = clock_now_monotonic_wall_us();
    copy_cstr(msg->topic, MSG_BUS_MAX_TOPIC_LEN, resolved_topic);
    if (sender) copy_cstr(msg->sender, MSG_BUS_MAX_SENDER_LEN, sender);
    else msg->sender[0] = '\0';
    msg->msg_id         = atomic_fetch_add(&bus->msg_id_counter, 1);
    msg->type           = MSG_TYPE_PUBLISH;
    msg->timestamp_us   = msg_ts;
    msg->topic_idx      = ti;
    msg->data_size      = size;
    msg->type_id        = 0;
    msg->schema_hash    = 0;
    msg->schema_version = 0;
    msg->endian_marker  = 0;
    msg->payload_kind   = MSG_PAYLOAD_LOANED;
    memset(&msg->shm_ref, 0, sizeof(msg->shm_ref));
    msg->_shm_ptr = NULL;
    msg->_loaned_data = (const uint8_t*)data;
    msg->_loaned_release = release_fn;
    msg->_loaned_release_ctx = release_user_data;

    int gate = bus_qos_gate(bus, ti, resolved_topic);
    if (gate != 0) {
        /* QoS 丢弃：所有权仍归调用方（不调用 release_fn），与头文件
         * 「失败时仍由调用者负责释放」契约一致。旧实现替调用方 release
         * 后返回 0，调用方以为已入队、缓冲却已被释放。 */
        msg->_loaned_data = NULL;
        msg->_loaned_release = NULL;
        msg->_loaned_release_ctx = NULL;
        msg_pool_push(&bus->pool, msg);
        bus_topic_unpin(bus, ti);
        bus_api_leave(bus);
        return gate;
    }
    int ret = bus_enqueue(bus, msg, ti, resolved_topic, msg_ts);
    if (ret != 0) {
        msg->_loaned_data = NULL;
        msg->_loaned_release = NULL;
        msg->_loaned_release_ctx = NULL;
        msg_pool_push(&bus->pool, msg);
    }
    bus_topic_unpin(bus, ti);
    bus_api_leave(bus);
    return ret;
}

int message_bus_subscribe(MessageBus* bus, const char* topic,
                          MessageCallback callback, void* user_data) {
    if (!bus || !bus_valid_topic(topic) || !callback)
        return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;

    pthread_mutex_lock(&bus->sub_mutex);
    subs_write_begin(bus);

    /* 复用已注销槽位，但仅当其在途回调已排空（in_flight==0）：旧订阅
     * 的 unsubscribe 等待与新订阅共用同一计数时，新回调会把旧等待
     * 无限延期（持续流量下旧 unsubscribe 永不返回）。排空前宁可追加
     * 新槽位，表满则如实 ERR_OVERFLOW。 */
    SubEntry* e = NULL;
    int sub_n = atomic_load(&bus->sub_count);
    for (int i = 0; i < sub_n; i++) {
        if (!atomic_load(&bus->subs[i].active) &&
            atomic_load(&bus->subs[i].in_flight) == 0) {
            e = &bus->subs[i];
            break;
        }
    }

    if (!e) {
        if (sub_n >= MSG_BUS_MAX_SUBSCRIBERS) {
            LOG_WARN("message_bus", "SUB_OVERFLOW: topic '%s' cb=%p ud=%p — subscriber table "
                     "full (%d/%d), subscription dropped!",
                     topic, (void*)callback, user_data,
                     sub_n, MSG_BUS_MAX_SUBSCRIBERS);
            subs_write_end(bus);
            pthread_mutex_unlock(&bus->sub_mutex);
            bus_api_leave(bus);
            return ERR_OVERFLOW;
        }
        e = &bus->subs[sub_n];
        atomic_store(&bus->sub_count, sub_n + 1);
    }

    sub_topic_store(e, topic);
    atomic_store(&e->callback, callback);
    atomic_store(&e->user_data, user_data);
    /* in_flight 绝不重置：复用门已保证其为 0，但 seqlock 快照回滚等
     * 瞬态增减仍与本槽位配平，重置会让计数变负绕过等待。 */
    atomic_store(&e->active, true);
    update_subscriber_count(bus, topic);
    subs_write_end(bus);
    pthread_mutex_unlock(&bus->sub_mutex);
    bus_api_leave(bus);
    return 0;
}

/* unsubscribe 与 unsubscribe_ex 同语义：摘除订阅后等待在途回调全部
 * 返回才放行，调用方此后可安全释放 user_data。旧 plain 版不等，
 * 返回后回调仍在用 user_data——同族 UAF 只修了 _ex 一半。
 * 豁免只认自己：等待 in_flight 降到本线程正在执行的该槽位回调数，
 * 自注销不等自己（user_data 须活到当前回调返回），但在其它回调里
 * 反注册本订阅必须等在途回调全部返回——旧整体豁免可绕过等待保证。 */
static int unsubscribe_impl(MessageBus* bus, const char* topic,
                            MessageCallback callback, void* user_data,
                            bool match_user_data) {
    if (!bus || !bus_valid_topic(topic) || !callback)
        return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;

    int found_idx = -1;
    pthread_mutex_lock(&bus->sub_mutex);
    subs_write_begin(bus);
    int sub_n = atomic_load(&bus->sub_count);
    for (int i = 0; i < sub_n; i++) {
        SubEntry* s = &bus->subs[i];
        char t[MSG_BUS_MAX_TOPIC_LEN];
        sub_topic_load(s, t);
        if (atomic_load(&s->active) && strcmp(t, topic) == 0 &&
            atomic_load(&s->callback) == callback &&
            (!match_user_data || atomic_load(&s->user_data) == user_data)) {
            atomic_store(&s->active, false);
            found_idx = i;
            break;
        }
    }
    if (found_idx >= 0) update_subscriber_count(bus, topic);
    subs_write_end(bus);

    if (found_idx >= 0) {
        SubEntry* s = &bus->subs[found_idx];
        int self = bus_unsub_self_count(bus, BUS_CB_PLAIN, s);
        while (atomic_load(&s->in_flight) > self)
            pthread_cond_wait(&bus->sub_cv, &bus->sub_mutex);
    }
    pthread_mutex_unlock(&bus->sub_mutex);
    bus_api_leave(bus);
    return found_idx >= 0 ? 0 : ERR_NOT_FOUND;
}

int message_bus_unsubscribe(MessageBus* bus, const char* topic,
                            MessageCallback callback) {
    return unsubscribe_impl(bus, topic, callback, NULL, false);
}

int message_bus_unsubscribe_ex(MessageBus* bus, const char* topic,
                               MessageCallback callback, void* user_data) {
    return unsubscribe_impl(bus, topic, callback, user_data, true);
}

/* ── Req/Reply ───────────────────────────────────────── */

int message_bus_request(MessageBus* bus, const char* topic, const char* sender,
                        const void* data, uint32_t size,
                        Message* reply, uint32_t timeout_ms) {
    if (!bus || !bus_valid_publish_topic(topic) || !bus_valid_sender(sender) ||
        !reply)
        return ERR_INVALID_PARAM;
    if (size > MSG_INLINE_MAX_SIZE) return ERR_OVERFLOW;
    if (!data && size > 0) return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;

    /* request 与 publish 同口径过 remap：旧实现 remap 只覆盖 publish，
     * add_remap(svc/a->svc/b) 后 publish 正常路由、request 却立即
     * ERR_NOT_FOUND，口径分叉未明说（可靠性席实锤）。 */
    char remapped_topic[MSG_BUS_MAX_TOPIC_LEN];
    const char* resolved_topic =
        bus_resolve_remap(bus, topic, remapped_topic);

    uint32_t req_id = atomic_fetch_add(&bus->msg_id_counter, 1);

    ReplySlot* slot = NULL;
    for (int i = 0; i < MAX_PENDING_REPLIES; i++) {
        ReplySlot* s = &bus->reply_slots[i];
        pthread_mutex_lock(&s->mutex);
        if (!s->done && s->req_id == 0) {
            slot = s;
            slot->req_id  = req_id;
            slot->done    = false;
            slot->aborted = false;
            slot->error   = 0;
            break; /* keep slot->mutex locked */
        }
        pthread_mutex_unlock(&s->mutex);
    }
    if (!slot) {
        bus_api_leave(bus);
        return ERR_OVERFLOW;
    }

    Message* req = msg_alloc(bus);
    if (!req) {
        slot->req_id = 0;
        pthread_mutex_unlock(&slot->mutex);
        bus_api_leave(bus);
        return ERR_NOMEM;
    }
    copy_cstr(req->topic, MSG_BUS_MAX_TOPIC_LEN, resolved_topic);
    /* sender/topic_idx 必须显式初始化：旧实现 malloc 不清零，sender 为
     * NULL 时 handler 读到的是堆垃圾身份。 */
    if (sender) copy_cstr(req->sender, MSG_BUS_MAX_SENDER_LEN, sender);
    else req->sender[0] = '\0';
    req->msg_id         = req_id;
    req->type           = MSG_TYPE_REQUEST;
    req->timestamp_us   = clock_now_monotonic_wall_us();
    req->topic_idx      = -1;
    req->data_size      = size;
    req->type_id        = 0;
    req->schema_hash    = 0;
    req->schema_version = 0;
    req->endian_marker  = 0;
    req->payload_kind   = MSG_PAYLOAD_INLINE;
    memset(&req->shm_ref, 0, sizeof(req->shm_ref));
    req->_shm_ptr = NULL;
    req->_loaned_data = NULL;
    req->_loaned_release = NULL;
    req->_loaned_release_ctx = NULL;
    if (size > 0) memcpy(req->data, data, size);

    if (rb_push(shard_for(bus->shards, req_id), req) != 0) {
        msg_pool_push(&bus->pool, req);
        slot->req_id = 0;
        pthread_mutex_unlock(&slot->mutex);
        bus_api_leave(bus);
        return ERR_OVERFLOW;
    }

    /* 等待回复（slot->mutex 已持有）。循环重查条件防虚假唤醒；
     * destroy 置 aborted 唤醒全部等待者以 ERR_BUSY 返回。 */
    int ret = 0;
    if (timeout_ms == 0) {
        while (!slot->done && !slot->aborted)
            pthread_cond_wait(&slot->cond, &slot->mutex);
    } else {
        struct timespec deadline;
        flow_pal_clock_gettime_realtime(&deadline);
        deadline.tv_sec  += timeout_ms / 1000;
        deadline.tv_nsec += (timeout_ms % 1000) * 1000000LL;
        if (deadline.tv_nsec >= 1000000000LL) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000LL;
        }
        while (!slot->done && !slot->aborted) {
            if (pthread_cond_timedwait(&slot->cond, &slot->mutex,
                                       &deadline) != 0)
                break;   /* ETIMEDOUT 或错误：下方统一判定 */
        }
    }
    if (slot->aborted && !slot->done) ret = ERR_BUSY;
    else if (!slot->done) ret = ERR_TIMEOUT;
    else if (slot->error != 0) ret = slot->error;
    else *reply = slot->reply;
    slot->done    = false;
    slot->aborted = false;
    slot->error   = 0;
    slot->req_id  = 0;
    pthread_mutex_unlock(&slot->mutex);
    bus_api_leave(bus);
    return ret;
}

int message_bus_register_service(MessageBus* bus, const char* topic,
                                  ServiceHandler handler, void* user_data) {
    if (!bus || !bus_valid_publish_topic(topic) || !handler)
        return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;
    pthread_mutex_lock(&bus->svc_mutex);
    for (int i = 0; i < bus->svc_count; i++) {
        if (bus->svcs[i].active && strcmp(bus->svcs[i].topic, topic) == 0) {
            pthread_mutex_unlock(&bus->svc_mutex);
            bus_api_leave(bus);
            return ERR_BUSY;   /* 重复注册如实报错，不覆盖旧 handler */
        }
    }
    /* 复用已注销且在途 handler 已排空的槽位（同订阅槽位代际隔离）。 */
    SvcEntry* e = NULL;
    for (int i = 0; i < bus->svc_count; i++) {
        if (!bus->svcs[i].active &&
            atomic_load(&bus->svcs[i].in_flight) == 0) {
            e = &bus->svcs[i]; break;
        }
    }
    if (!e) {
        if (bus->svc_count >= MSG_BUS_MAX_TOPICS) {
            pthread_mutex_unlock(&bus->svc_mutex);
            bus_api_leave(bus);
            return ERR_OVERFLOW;
        }
        e = &bus->svcs[bus->svc_count++];
    }
    copy_cstr(e->topic, MSG_BUS_MAX_TOPIC_LEN, topic);
    e->handler   = handler;
    e->user_data = user_data;
    e->active    = true;
    pthread_mutex_unlock(&bus->svc_mutex);
    bus_api_leave(bus);
    return 0;
}

int message_bus_unregister_service(MessageBus* bus, const char* topic) {
    if (!bus || !bus_valid_publish_topic(topic)) return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;
    pthread_mutex_lock(&bus->svc_mutex);
    SvcEntry* found = NULL;
    for (int i = 0; i < bus->svc_count; i++) {
        if (bus->svcs[i].active && strcmp(bus->svcs[i].topic, topic) == 0) {
            bus->svcs[i].active = false;
            found = &bus->svcs[i];
            break;
        }
    }
    /* 等在途 handler 返回后才放行（只豁免本线程正在跑的该 handler）。 */
    if (found) {
        int self = bus_unsub_self_count(bus, BUS_CB_SVC, found);
        while (atomic_load(&found->in_flight) > self)
            pthread_cond_wait(&bus->svc_cv, &bus->svc_mutex);
    }
    pthread_mutex_unlock(&bus->svc_mutex);
    bus_api_leave(bus);
    return found ? 0 : ERR_NOT_FOUND;
}

/* ── Zero-Copy ───────────────────────────────────────── */

int message_bus_subscribe_zero_copy(MessageBus* bus, const char* topic,
                                     ZeroCopyCallback callback,
                                     void* user_data) {
    if (!bus || !bus_valid_topic(topic) || !callback)
        return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;
    pthread_mutex_lock(&bus->zc_mutex);
    /* 复用已注销且在途回调已排空的槽位（同订阅槽位代际隔离）。 */
    ZcSubEntry* e = NULL;
    for (int i = 0; i < bus->zc_sub_count; i++) {
        if (!bus->zc_subs[i].active &&
            atomic_load(&bus->zc_subs[i].in_flight) == 0) {
            e = &bus->zc_subs[i]; break;
        }
    }
    if (!e) {
        if (bus->zc_sub_count >= MSG_BUS_MAX_SUBSCRIBERS) {
            pthread_mutex_unlock(&bus->zc_mutex);
            bus_api_leave(bus);
            return ERR_OVERFLOW;
        }
        e = &bus->zc_subs[bus->zc_sub_count++];
    }
    copy_cstr(e->topic, MSG_BUS_MAX_TOPIC_LEN, topic);
    e->callback  = callback;
    e->user_data = user_data;
    e->active    = true;
    pthread_mutex_unlock(&bus->zc_mutex);
    bus_api_leave(bus);
    return 0;
}

int message_bus_unsubscribe_zero_copy(MessageBus* bus, const char* topic,
                                       ZeroCopyCallback callback) {
    if (!bus || !bus_valid_topic(topic) || !callback)
        return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;
    pthread_mutex_lock(&bus->zc_mutex);
    ZcSubEntry* found = NULL;
    for (int i = 0; i < bus->zc_sub_count; i++) {
        if (bus->zc_subs[i].active &&
            strcmp(bus->zc_subs[i].topic, topic) == 0 &&
            bus->zc_subs[i].callback == callback) {
            bus->zc_subs[i].active = false;
            found = &bus->zc_subs[i];
            break;
        }
    }
    /* 等在途回调返回才放行（只豁免本线程正在跑的该回调）：旧实现
     * 摘除即返回，快照已取的回调随后仍以已释放的 user_data 被调用。 */
    if (found) {
        int self = bus_unsub_self_count(bus, BUS_CB_ZC, found);
        while (atomic_load(&found->in_flight) > self)
            pthread_cond_wait(&bus->zc_cv, &bus->zc_mutex);
    }
    pthread_mutex_unlock(&bus->zc_mutex);
    bus_api_leave(bus);
    return found ? 0 : ERR_NOT_FOUND;
}

int message_bus_publish_zero_copy(MessageBus* bus, const char* topic,
                                   const char* sender,
                                   const void* data, uint32_t data_size) {
    if (!bus || !bus_valid_publish_topic(topic) || !bus_valid_sender(sender))
        return ERR_INVALID_PARAM;
    if (data_size > MSG_ARENA_MAX_PAYLOAD_SIZE) return ERR_OVERFLOW;
    if (!data && data_size > 0) return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;

    /* remap 只解析一次：zc 匹配与 copy 入队用同一路由 topic（旧实现
     * zc 按原名匹配、copy 按 remap 后名字入队，同一消息两条路由）。 */
    char remapped_topic[MSG_BUS_MAX_TOPIC_LEN];
    const char* resolved_topic =
        bus_resolve_remap(bus, topic, remapped_topic);

    /* topic 表满在通知 zc 回调之前拒绝：copy 路径注定 ERR_OVERFLOW
     * 时先投 zc 再报错是部分投递冒充整单失败。pin 必须跨 zc 回调
     * 持有到 copy 入队完成：预检后 unpin，回调内（或并发线程）可把
     * 本条目回收并占满全表，copy 重新解析失败——zc 已投递、整单
     * 报负，头文件「不部分投递」被打破。持 pin 时回调填显式条目
     * 会在最后一槽得到显式 ERR_OVERFLOW（显形），挤不掉在途 topic。 */
    int ti = bus_topic_entry(bus, resolved_topic);
    if (ti < 0) {
        bus_api_leave(bus);
        return ERR_OVERFLOW;
    }

    uint32_t msg_id = atomic_fetch_add(&bus->msg_id_counter, 1);
    uint64_t ts     = clock_now_monotonic_wall_us();
    atomic_fetch_add(&bus->stat_zc_published, 1);

    typedef struct { ZeroCopyCallback cb; void* ud; ZcSubEntry* src; } ZcSnap;
    ZcSnap snap[MSG_BUS_MAX_SUBSCRIBERS];
    int snap_count = 0;

    pthread_mutex_lock(&bus->zc_mutex);
    for (int i = 0; i < bus->zc_sub_count; i++) {
        ZcSubEntry* s = &bus->zc_subs[i];
        if (!s->active) continue;
        if (!topic_match(s->topic, resolved_topic)) continue;
        atomic_fetch_add(&s->in_flight, 1);
        snap[snap_count++] = (ZcSnap){ s->callback, s->user_data, s };
    }
    pthread_mutex_unlock(&bus->zc_mutex);

    const void* zc_pin_entries[MSG_BUS_MAX_SUBSCRIBERS];
    for (int i = 0; i < snap_count; i++) zc_pin_entries[i] = snap[i].src;
    bool zc_pins_ok = bus_snap_pin_push(bus, BUS_CB_ZC, zc_pin_entries,
                                        snap_count);
    if (!zc_pins_ok && snap_count > 0)
        atomic_fetch_add(&bus->stat_dropped, (uint64_t)snap_count);
    int zc_delivered = 0;
    for (int i = 0; zc_pins_ok && i < snap_count; i++) {
        /* Same skip-if-unsubscribed-before-its-turn rule as plain
         * dispatch; zc active/identity are plain fields under
         * zc_mutex (unsubscribe waiters release it in cond_wait,
         * and a same-thread earlier-callback unsubscribe has
         * already returned via pin exemption, so no deadlock). */
        pthread_mutex_lock(&bus->zc_mutex);
        bool zc_live = snap[i].src->active &&
                       snap[i].src->callback == snap[i].cb &&
                       snap[i].src->user_data == snap[i].ud;
        pthread_mutex_unlock(&bus->zc_mutex);
        if (!zc_live) continue;
        if (!bus_cb_push(bus, BUS_CB_ZC, snap[i].src)) {
            atomic_fetch_add(&bus->stat_dropped, 1);  /* OOM 跳过显形 */
            continue;
        }
        snap[i].cb(resolved_topic, sender ? sender : "", msg_id, ts,
                   data, data_size, snap[i].ud);
        bus_cb_pop(bus, BUS_CB_ZC, snap[i].src);
        atomic_fetch_add(&bus->stat_zc_delivered, 1);
        zc_delivered++;
    }
    for (int i = 0; i < snap_count; i++)
        atomic_fetch_sub(&snap[i].src->in_flight, 1);
    if (snap_count > 0) {
        pthread_mutex_lock(&bus->zc_mutex);
        pthread_cond_broadcast(&bus->zc_cv);
        pthread_mutex_unlock(&bus->zc_mutex);
    }
    if (zc_pins_ok) bus_snap_pin_pop(snap_count);

    /* copy 路径失败（队列满/QoS 丢弃）如实报错：旧实现吞掉 publish
     * 返回值、只报 zc 通知数，普通订阅者没收到也报成功。 */
    int copy_ret = publish_typed_impl(bus, resolved_topic, sender, NULL,
                                      data, data_size, true, ti);
    bus_topic_unpin(bus, ti);
    bus_api_leave(bus);
    /* 返回实际通知数：OOM 跳过的回调不算通知（旧实现返回快照数，
     * 跳过也报已通知）。 */
    return copy_ret != 0 ? copy_ret : zc_delivered;
}

/* ── Stats ───────────────────────────────────────────── */

void message_bus_get_stats(MessageBus* bus,
                           uint64_t* published_count,
                           uint64_t* delivered_count,
                           uint64_t* dropped_count) {
    if (!bus_api_enter(bus)) return;
    if (published_count) *published_count = atomic_load(&bus->stat_published);
    if (delivered_count) *delivered_count = atomic_load(&bus->stat_delivered);
    if (dropped_count)   *dropped_count   = atomic_load(&bus->stat_dropped);
    bus_api_leave(bus);
}

void message_bus_get_zc_stats(MessageBus* bus,
                               uint64_t* zc_published, uint64_t* zc_delivered) {
    if (!bus_api_enter(bus)) return;
    if (zc_published) *zc_published = atomic_load(&bus->stat_zc_published);
    if (zc_delivered) *zc_delivered = atomic_load(&bus->stat_zc_delivered);
    bus_api_leave(bus);
}

/* ══════════════════════════════════════════════════════════ */
/* QoS & Per-Topic Statistics                                */
/* ══════════════════════════════════════════════════════════ */

int message_bus_set_topic_qos(MessageBus* bus, const char* topic,
                              const TopicQos* qos) {
    if (!bus || !bus_valid_publish_topic(topic) || !qos)
        return ERR_INVALID_PARAM;
    /* 枚举/depth 校验：非法值旧实现静默降级为 DROP_OLDEST/best_effort
     * 并返回 0，配置拼写错误无从发现。depth 上限为全部分片总容量，
     * 超出部分永远达不到、只会掩盖配置错误。 */
    if (qos->reliability != QOS_BEST_EFFORT &&
        qos->reliability != QOS_RELIABLE)
        return ERR_INVALID_PARAM;
    if (qos->policy != QOS_DROP_OLDEST && qos->policy != QOS_DROP_LATEST &&
        qos->policy != QOS_BLOCK)
        return ERR_INVALID_PARAM;
    if (qos->transport != TRANSPORT_INTRA && qos->transport != TRANSPORT_SHM &&
        qos->transport != TRANSPORT_TCP && qos->transport != TRANSPORT_DDS)
        return ERR_INVALID_PARAM;
    if (qos->depth > MSG_BUS_QUEUE_SIZE * MSG_BUS_DISPATCH_THREADS)
        return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;

    uint32_t qf = (qos->reliability == QOS_RELIABLE) ? QOS_FLAG_RELIABLE : 0u;
    if (qos->policy == QOS_DROP_LATEST) qf |= QOS_FLAG_DROP_LATEST;
    if (qos->policy == QOS_BLOCK)       qf |= QOS_FLAG_BLOCK;

    pthread_mutex_lock(&bus->topic_mutex);
    for (int i = 0; i < atomic_load(&bus->topic_count); i++) {
        if (topic_name_matches(&bus->topic_entries[i], topic)) {
            bus->topic_entries[i].qos_explicit = true;
            bus->topic_entries[i].qos = *qos;
            atomic_store(&bus->topic_entries[i].qos_packed,
                         ((uint64_t)qf << 32) |
                         (qos->depth > 0 ? qos->depth
                                         : MSG_BUS_QUEUE_SIZE));
            atomic_store(&bus->topic_entries[i].qos_timing_packed,
                         ((uint64_t)qos->deadline_ms << 32) |
                         qos->lifespan_ms);
            if (qos->lifespan_ms > 0)
                atomic_store(&bus->has_lifespan_topics, true);
            pthread_mutex_unlock(&bus->topic_mutex);
            bus_api_leave(bus);
            return 0;
        }
    }
    int tc = atomic_load(&bus->topic_count);
    int idx = -1;
    if (tc < BUS_MAX_TOPIC_ENTRIES) {
        idx = tc;
        topic_entry_reset_locked(bus, idx, topic, qos, qf);
        atomic_store_explicit(&bus->topic_count, tc + 1, memory_order_release);
    } else if ((idx = topic_evict_candidate_locked(bus)) >= 0) {
        /* 表满回收空闲非显式条目给显式 QoS 预建，与发布路径同口径；
         * 显式条目本身此后不回收，配置不静默丢失。 */
        char evicted[MSG_BUS_MAX_TOPIC_LEN];
        topic_name_load(&bus->topic_entries[idx], evicted);
        topic_entry_reset_locked(bus, idx, topic, qos, qf);
        topic_log_eviction(bus, evicted, topic);
    }
    pthread_mutex_unlock(&bus->topic_mutex);
    bus_api_leave(bus);
    return idx >= 0 ? 0 : ERR_OVERFLOW;
}

const TopicQos* message_bus_get_topic_qos(MessageBus* bus, const char* topic) {
    if (!bus || !bus_valid_publish_topic(topic)) return NULL;
    if (!bus_api_enter(bus)) return NULL;
    const TopicQos* q = NULL;
    pthread_mutex_lock(&bus->topic_mutex);
    for (int i = 0; i < atomic_load(&bus->topic_count); i++) {
        if (topic_name_matches(&bus->topic_entries[i], topic)) {
            q = &bus->topic_entries[i].qos;
            break;
        }
    }
    pthread_mutex_unlock(&bus->topic_mutex);
    bus_api_leave(bus);
    /* 返回内部指针（存量 API）：仅在 bus 存活且无人并发 set_topic_qos
     * 时可读，调用方不得写入。非显式 QoS 条目表满时可被回收复用，
     * 指针随即指向新 topic 的 QoS——需要长期持有先 set_topic_qos
     * 标记显式（显式条目不回收）。登记为后续刀改拷贝出参。 */
    return q;
}

/* 读时合并各无锁计数到对外 TopicStats（调用方须持 topic_mutex）。 */
static void merge_topic_stats(MessageBus* bus, int i, TopicStats* out) {
    typeof(bus->topic_entries[0])* e = &bus->topic_entries[i];
    *out = e->stats;
    out->qos = e->qos;
    topic_name_load(e, out->topic);
    out->publish_count       = atomic_load(&e->pub_count);
    out->deliver_count       = atomic_load(&e->deliver_count);
    out->drop_count          = atomic_load(&e->drop_count);
    out->deadline_violations = atomic_load(&e->deadline_violations);
    out->total_latency_us    = atomic_load(&e->total_latency_us);
    out->min_latency_us      = atomic_load(&e->min_latency_us);
    out->max_latency_us      = atomic_load(&e->max_latency_us);
    out->last_publish_us     = atomic_load(&e->last_publish_us);
    out->frequency_hz        = (double)atomic_load(&e->freq_mhz) / 1000.0;

    LatencyRing combined;
    memset(&combined, 0, sizeof(combined));
    for (int t = 0; t < MSG_BUS_DISPATCH_THREADS; t++) {
        const LatencyRing* r = &e->lat_ring_t[t];
        uint32_t start = (r->head + BUS_LATENCY_RING_SIZE - r->count) %
                         BUS_LATENCY_RING_SIZE;
        for (uint32_t k = 0; k < r->count; k++)
            lat_ring_push(&combined,
                          r->samples[(start + k) % BUS_LATENCY_RING_SIZE]);
    }
    lat_ring_percentiles(&combined, &out->p50_latency_us, &out->p99_latency_us);
}

int message_bus_get_topic_stats(MessageBus* bus, const char* topic,
                                TopicStats* stats) {
    if (!bus || !bus_valid_publish_topic(topic) || !stats)
        return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;
    int ret = ERR_NOT_FOUND;
    pthread_mutex_lock(&bus->topic_mutex);
    for (int i = 0; i < atomic_load(&bus->topic_count); i++) {
        if (topic_name_matches(&bus->topic_entries[i], topic)) {
            merge_topic_stats(bus, i, stats);
            ret = 0;
            break;
        }
    }
    pthread_mutex_unlock(&bus->topic_mutex);
    bus_api_leave(bus);
    return ret;
}

int message_bus_topic_pending(MessageBus* bus, const char* topic) {
    if (!bus || !bus_valid_publish_topic(topic)) return -1;
    if (!bus_api_enter(bus)) return -1;
    int pending = -1;
    pthread_mutex_lock(&bus->topic_mutex);
    for (int i = 0; i < atomic_load(&bus->topic_count); i++) {
        if (topic_name_matches(&bus->topic_entries[i], topic)) {
            pending = (int)atomic_load(&bus->topic_entries[i].pending_count);
            break;
        }
    }
    pthread_mutex_unlock(&bus->topic_mutex);
    bus_api_leave(bus);
    return pending;
}

int message_bus_topic_is_full(MessageBus* bus, const char* topic) {
    if (!bus || !bus_valid_publish_topic(topic)) return -1;
    if (!bus_api_enter(bus)) return -1;
    int full = -1;
    pthread_mutex_lock(&bus->topic_mutex);
    for (int i = 0; i < atomic_load(&bus->topic_count); i++) {
        if (topic_name_matches(&bus->topic_entries[i], topic)) {
            uint32_t depth = (uint32_t)atomic_load(
                &bus->topic_entries[i].qos_packed);
            full = atomic_load(&bus->topic_entries[i].pending_count) >= depth
                       ? 1 : 0;
            break;
        }
    }
    pthread_mutex_unlock(&bus->topic_mutex);
    bus_api_leave(bus);
    return full;
}

/* 主动读取最新一条（不消费）：扫描全部分片取 msg_id 最大者，在分片锁
 * 内拷贝，与分发线程 rb_pop 互斥防 UAF。topic 先过 remap 与发布口径
 * 一致。只读不消费，广播分发不受影响。 */
int message_bus_peek_latest(MessageBus* bus, const char* topic, Message* out) {
    if (!bus || !bus_valid_publish_topic(topic) || !out)
        return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;
    char remapped_topic[MSG_BUS_MAX_TOPIC_LEN];
    const char* resolved_topic =
        bus_resolve_remap(bus, topic, remapped_topic);

    Message* latest = NULL;
    for (int s = 0; s < MSG_BUS_DISPATCH_THREADS; s++)
        pthread_mutex_lock(&bus->shards[s].mutex);
    for (int s = 0; s < MSG_BUS_DISPATCH_THREADS; s++) {
        RingBuffer* q = &bus->shards[s];
        for (uint32_t i = 0; i < q->count; i++) {
            uint32_t idx = (q->tail + i) % MSG_BUS_QUEUE_SIZE;
            Message* m   = q->msgs[idx];
            if (m->type == MSG_TYPE_PUBLISH &&
                strcmp(m->topic, resolved_topic) == 0 &&
                (!latest || m->msg_id > latest->msg_id)) latest = m;
        }
    }
    int ret = ERR_NOT_FOUND;
    if (latest) {
        message_bus_copy_message(out, latest);
        ret = 0;
    }
    for (int s = MSG_BUS_DISPATCH_THREADS - 1; s >= 0; s--)
        pthread_mutex_unlock(&bus->shards[s].mutex);
    bus_api_leave(bus);
    return ret;
}

int message_bus_list_topics(MessageBus* bus, char topics[][64], int max) {
    if (!bus || !topics || max <= 0) return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;
    pthread_mutex_lock(&bus->topic_mutex);
    int tc = atomic_load(&bus->topic_count);
    int n = (tc < max) ? tc : max;
    for (int i = 0; i < n; i++)
        topic_name_load(&bus->topic_entries[i], topics[i]);
    pthread_mutex_unlock(&bus->topic_mutex);
    bus_api_leave(bus);
    return n;
}

int message_bus_get_all_topic_stats(MessageBus* bus, TopicStats* stats,
                                    int max) {
    if (!bus || !stats || max <= 0) return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;
    pthread_mutex_lock(&bus->topic_mutex);
    int tc = atomic_load(&bus->topic_count);
    int n = (tc < max) ? tc : max;
    for (int i = 0; i < n; i++)
        merge_topic_stats(bus, i, &stats[i]);
    pthread_mutex_unlock(&bus->topic_mutex);
    bus_api_leave(bus);
    return n;
}

/* ══════════════════════════════════════════════════════════ */
/* Topic Remap                                                */
/* ══════════════════════════════════════════════════════════ */

int message_bus_add_remap(MessageBus* bus, const char* from, const char* to) {
    if (!bus || !bus_valid_publish_topic(from) ||
        !bus_valid_publish_topic(to))
        return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;
    pthread_mutex_lock(&bus->remap_mutex);
    for (int i = 0; i < bus->remap_count; i++) {
        if (bus->remaps[i].active && strcmp(bus->remaps[i].from, from) == 0) {
            copy_cstr(bus->remaps[i].to, MSG_BUS_MAX_TOPIC_LEN, to);
            pthread_mutex_unlock(&bus->remap_mutex);
            bus_api_leave(bus);
            return 0;
        }
    }
    /* 复用已删除槽位（旧实现只追加，add/remove 循环 32 次后永久满）。 */
    RemapEntry* e = NULL;
    for (int i = 0; i < bus->remap_count; i++) {
        if (!bus->remaps[i].active) { e = &bus->remaps[i]; break; }
    }
    if (!e) {
        if (bus->remap_count >= BUS_MAX_REMAPS) {
            pthread_mutex_unlock(&bus->remap_mutex);
            bus_api_leave(bus);
            return ERR_OVERFLOW;
        }
        e = &bus->remaps[bus->remap_count++];
    }
    copy_cstr(e->from, MSG_BUS_MAX_TOPIC_LEN, from);
    copy_cstr(e->to, MSG_BUS_MAX_TOPIC_LEN, to);
    e->active = true;
    atomic_store(&bus->remap_active, true);
    pthread_mutex_unlock(&bus->remap_mutex);
    bus_api_leave(bus);
    return 0;
}

int message_bus_remove_remap(MessageBus* bus, const char* from) {
    if (!bus || !bus_valid_publish_topic(from)) return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;
    int ret = ERR_NOT_FOUND;
    pthread_mutex_lock(&bus->remap_mutex);
    for (int i = 0; i < bus->remap_count; i++) {
        if (bus->remaps[i].active &&
            strcmp(bus->remaps[i].from, from) == 0) {
            bus->remaps[i].active = false;
            bool any = false;
            for (int j = 0; j < bus->remap_count; j++)
                if (bus->remaps[j].active) { any = true; break; }
            atomic_store(&bus->remap_active, any);
            ret = 0;
            break;
        }
    }
    pthread_mutex_unlock(&bus->remap_mutex);
    bus_api_leave(bus);
    return ret;
}

void message_bus_resolve_topic(MessageBus* bus, const char* topic,
                               char* out_topic) {
    if (!topic || !out_topic) return;
    if (!bus_api_enter(bus)) {
        /* bus 不存在或正在销毁：不读 remap 表，原名返回。 */
        copy_cstr(out_topic, MSG_BUS_MAX_TOPIC_LEN, topic);
        return;
    }
    char remapped_topic[MSG_BUS_MAX_TOPIC_LEN];
    const char* resolved = bus_resolve_remap(bus, topic, remapped_topic);
    copy_cstr(out_topic, MSG_BUS_MAX_TOPIC_LEN, resolved);
    bus_api_leave(bus);
}

ShmArena* message_bus_arena(MessageBus* bus) {
    if (!bus_api_enter(bus)) return NULL;
    ShmArena* arena = bus->arena;
    bus_api_leave(bus);
    /* 存量 API 返回裸指针：仅 bus 存活期间有效，destroy 后失效。 */
    return arena;
}

/* loan 注册表上限：待 commit 的 loan 正常只是 begin→填充→commit
 * 的短暂窗口，上限防 begin 不 commit 无界积压。满时 loan_begin
 * 显式 ERR_OVERFLOW，不静默丢登记（丢了 commit 必被拒、更误导）。 */
#define BUS_MAX_OUTSTANDING_LOANS 4096
static void bus_loan_hash_insert_locked(MessageBus* bus, int slot);

int message_bus_loan_begin(MessageBus* bus, uint32_t size,
                           ShmPayloadRef* out_ref, void** out_ptr) {
    if (!bus || !out_ref || !out_ptr || size == 0 ||
        size > MSG_ARENA_MAX_PAYLOAD_SIZE)
        return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;
    /* 先在锁内从空闲链表预留槽位（state=3），arena alloc 移出
     * loan_mutex：旧实现持锁线性扫至多 4096 槽+锁内 alloc，多
     * 生产者并发 loan 全 bus 串行。预留失败（表满）显式报错。 */
    pthread_mutex_lock(&bus->loan_mutex);
    int slot = bus->loans_free_head;
    if (slot >= 0) {
        bus->loans_free_head = bus->loans[slot].next_free;
    } else if (bus->loans_cap < BUS_MAX_OUTSTANDING_LOANS) {
        int ncap = bus->loans_cap ? bus->loans_cap * 2 : 64;
        if (ncap > BUS_MAX_OUTSTANDING_LOANS)
            ncap = BUS_MAX_OUTSTANDING_LOANS;
        void* nl = realloc(bus->loans,
                           (size_t)ncap * sizeof(*bus->loans));
        if (nl) {
            bus->loans = nl;
            for (int i = ncap - 1; i > bus->loans_cap; i--) {
                bus->loans[i].state = 0;
                bus->loans[i].next_free = bus->loans_free_head;
                bus->loans_free_head = i;
            }
            slot = bus->loans_cap;
            bus->loans_cap = ncap;
        }
    }
    if (slot >= 0) bus->loans[slot].state = 3;
    pthread_mutex_unlock(&bus->loan_mutex);
    if (slot < 0) {
        LOG_ERROR("message_bus",
                  "loan registry full (%d outstanding): loan_begin "
                  "rejected (commit or abort outstanding loans)",
                  bus->loans_cap);
        bus_api_leave(bus);
        return ERR_OVERFLOW;
    }
    if (!bus->arena ||
        shm_arena_alloc(bus->arena, size, 8u, out_ref, out_ptr) != 0) {
        pthread_mutex_lock(&bus->loan_mutex);
        bus->loans[slot].state = 0;
        bus->loans[slot].next_free = bus->loans_free_head;
        bus->loans_free_head = slot;
        pthread_mutex_unlock(&bus->loan_mutex);
        bus_api_leave(bus);
        return ERR_OVERFLOW;
    }
    pthread_mutex_lock(&bus->loan_mutex);
    bus->loans[slot].ref = *out_ref;
    bus->loans[slot].state = 1;
    bus_loan_hash_insert_locked(bus, slot);
    pthread_mutex_unlock(&bus->loan_mutex);
    bus_api_leave(bus);
    return 0;
}

static bool bus_loan_ref_matches(const ShmPayloadRef* r,
                                 const ShmPayloadRef* ref) {
    return r->arena_id == ref->arena_id &&
           r->generation == ref->generation &&
           r->offset == ref->offset && r->size == ref->size &&
           r->flags == ref->flags && r->seq_end == ref->seq_end;
}

/* claim 一条已登记 loan：ref 须与登记逐字段一致。成功 claim 后
 * state=2 防并发重复 commit 同一 loan；commit 失败由
 * bus_loan_settle 退回待 commit 可重试（终态失败直接销账），
 * 成功销账。返回槽位号，-1=未登记/不一致/已在 commit 中。 */
static uint32_t bus_loan_hash(const ShmPayloadRef* r) {
    uint64_t h = 1469598103934665603ULL;
    const uint64_t fields[] = {
        r->arena_id, r->generation, r->offset,
        r->size, r->flags, r->seq_end,
    };
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        h ^= fields[i] + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h *= 1099511628211ULL;
    }
    return (uint32_t)(h >> 32) ^ (uint32_t)h;
}

/* 调用方须持 loan_mutex。 */
static void bus_loan_hash_insert_locked(MessageBus* bus, int slot) {
    unsigned b = bus_loan_hash(&bus->loans[slot].ref) &
                 (BUS_LOAN_HASH_BUCKETS - 1);
    bus->loans[slot].hash_next = bus->loan_buckets[b];
    bus->loan_buckets[b] = slot;
}

/* 调用方须持 loan_mutex；槽位不在链上时无操作。 */
static void bus_loan_hash_remove_locked(MessageBus* bus, int slot) {
    unsigned b = bus_loan_hash(&bus->loans[slot].ref) &
                 (BUS_LOAN_HASH_BUCKETS - 1);
    int* cur = &bus->loan_buckets[b];
    while (*cur >= 0) {
        if (*cur == slot) {
            *cur = bus->loans[slot].hash_next;
            bus->loans[slot].hash_next = -1;
            return;
        }
        cur = &bus->loans[*cur].hash_next;
    }
}

/* 按 ref 全字段哈希定位已登记槽位（state 1/2），未登记返回 -1。
 * 调用方须持 loan_mutex。链上只挂 state 1/2 槽位，begin 预留
 * （state=3）与空槽不入链，伪造 ref 哈希落空链即拒绝。 */
static int bus_loan_find_locked(MessageBus* bus, const ShmPayloadRef* ref) {
    unsigned b = bus_loan_hash(ref) & (BUS_LOAN_HASH_BUCKETS - 1);
    for (int i = bus->loan_buckets[b]; i >= 0;
         i = bus->loans[i].hash_next) {
        if (bus_loan_ref_matches(&bus->loans[i].ref, ref)) return i;
    }
    return -1;
}

static int bus_loan_claim(MessageBus* bus, const ShmPayloadRef* ref) {
    int slot = -1;
    pthread_mutex_lock(&bus->loan_mutex);
    int i = bus_loan_find_locked(bus, ref);
    if (i >= 0 && bus->loans[i].state == 1) {
        bus->loans[i].state = 2;
        slot = i;
    }
    pthread_mutex_unlock(&bus->loan_mutex);
    return slot;
}
/* consumed=true 销账回空闲链表；false 退回待 commit 可重试。 */
static void bus_loan_settle(MessageBus* bus, int slot, bool consumed) {
    if (slot < 0) return;
    pthread_mutex_lock(&bus->loan_mutex);
    if (slot < bus->loans_cap && bus->loans[slot].state == 2) {
        if (consumed) {
            bus_loan_hash_remove_locked(bus, slot);
            bus->loans[slot].state = 0;
            bus->loans[slot].next_free = bus->loans_free_head;
            bus->loans_free_head = slot;
        } else {
            bus->loans[slot].state = 1;
        }
    }
    pthread_mutex_unlock(&bus->loan_mutex);
}

int message_bus_loan_abort(MessageBus* bus, const ShmPayloadRef* ref) {
    if (!bus || !ref) return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;
    /* 放弃也是合法终态：登记了就必须有销账出口。旧实现只有 commit
     * 成功销账，transport abort/fault 丢弃/commit 失败放弃三条真实
     * 路径全不销账，累计 4096 次后 loan 通道永久 ERR_OVERFLOW
     * （两席亲跑实锤），除 destroy 外无恢复。 */
    int ret = ERR_NOT_FOUND;
    pthread_mutex_lock(&bus->loan_mutex);
    int i = bus_loan_find_locked(bus, ref);
    if (i >= 0) {
        if (bus->loans[i].state == 2) {
            ret = ERR_BUSY;   /* commit 进行中，不与 claim 抢账 */
        } else if (bus->loans[i].state == 1) {
            bus_loan_hash_remove_locked(bus, i);
            bus->loans[i].state = 0;
            bus->loans[i].next_free = bus->loans_free_head;
            bus->loans_free_head = i;
            ret = 0;
        }
    }
    pthread_mutex_unlock(&bus->loan_mutex);
    bus_api_leave(bus);
    return ret;
}

int message_bus_loan_commit(MessageBus* bus, const char* topic,
                            const char* sender, const char* type_name,
                            const ShmPayloadRef* ref, const void* ptr,
                            uint32_t actual_size) {
    if (!bus || !bus_valid_publish_topic(topic) || !bus_valid_sender(sender) ||
        !ref || !ptr || actual_size == 0 || actual_size > ref->size)
        return ERR_INVALID_PARAM;
    if (!bus_api_enter(bus)) return ERR_BUSY;

    /* ref 必须与 loan_begin 登记逐字段一致：size/seq_end 伪造放大
     * 在此被拒（actual_size<=ref->size 只验调用方自报的两个数）。
     * 未登记（含已消费的重复 commit）同样拒绝。 */
    int loan_slot = bus_loan_claim(bus, ref);
    if (loan_slot < 0) {
        bus_api_leave(bus);
        return ERR_INVALID_PARAM;
    }

    uint32_t msg_type_id = 0, msg_schema_hash = 0;
    uint8_t msg_schema_ver = 0;
    if (type_name) {
        const TypeRegistryEntry* te = serializer_lookup_by_name(type_name);
        if (!te) {
            LOG_ERROR("message_bus",
                      "loan_commit: unknown type_name '%s'", type_name);
            bus_loan_settle(bus, loan_slot, false);
            bus_api_leave(bus);
            return ERR_NOT_FOUND;
        }
        msg_type_id = te->type_id;
        msg_schema_hash = te->schema_hash;
        msg_schema_ver = te->schema_version;
    }
    /* ref 必须指向本 bus 的 arena 且仍有效，ptr 必须与 ref 解析出的
     * arena 地址一致：只验 ref 不验 ptr 时，拿真 ref 配任意 ptr 仍可
     * 投递伪造内容，ptr 指向无效内存时 copy_message 还会 memcpy 崩
     * （两席亲跑实锤）。_shm_ptr 一律用 resolve 结果，不信任调用方。 */
    const void* resolved_ptr =
        bus->arena ? shm_arena_resolve(bus->arena, ref) : NULL;
    if (!resolved_ptr || resolved_ptr != ptr) {
        /* 分清终态与可重试：arena 已环绕过期（is_valid 恒假）时
         * 重试永远不可能成功，退回待 commit 只会永久占槽——直接
         * 销账。ref 仍有效只是 ptr 不一致（伪造 ptr）则退回，
         * 真 ptr 重试仍可成功。 */
        bool terminal = !bus->arena ||
                        !shm_arena_is_valid(bus->arena, ref);
        bus_loan_settle(bus, loan_slot, terminal);
        bus_api_leave(bus);
        return ERR_INVALID_PARAM;
    }

    char remapped_topic[MSG_BUS_MAX_TOPIC_LEN];
    const char* resolved_topic =
        bus_resolve_remap(bus, topic, remapped_topic);
    /* 与 publish 同口径建 topic 条目、过 QoS 门、pending 记账：旧实现
     * topic_idx=-1 绕过全部 QoS/统计/lifespan，depth 形同虚设。 */
    int ti = bus_topic_entry(bus, resolved_topic);
    if (ti < 0) {   /* topic 表满拒绝；loan 退回可改投已有 topic/abort */
        bus_loan_settle(bus, loan_slot, false);
        bus_api_leave(bus);
        return ERR_OVERFLOW;
    }
    Message* msg = msg_alloc(bus);
    if (!msg) {
        bus_topic_unpin(bus, ti);
        bus_loan_settle(bus, loan_slot, false);
        bus_api_leave(bus);
        return ERR_NOMEM;
    }
    uint64_t msg_ts = clock_now_monotonic_wall_us();
    copy_cstr(msg->topic, MSG_BUS_MAX_TOPIC_LEN, resolved_topic);
    if (sender) copy_cstr(msg->sender, MSG_BUS_MAX_SENDER_LEN, sender);
    else msg->sender[0] = '\0';
    msg->msg_id         = atomic_fetch_add(&bus->msg_id_counter, 1);
    msg->type           = MSG_TYPE_PUBLISH;
    msg->timestamp_us   = msg_ts;
    msg->topic_idx      = ti;
    msg->data_size      = actual_size;
    msg->type_id        = msg_type_id;
    msg->schema_hash    = msg_schema_hash;
    msg->schema_version = msg_schema_ver;
    msg->endian_marker  = serializer_endian_marker();
    msg->payload_kind   = MSG_PAYLOAD_SHM_REF;
    msg->shm_ref = *ref;
    msg->shm_ref.size = actual_size;
    msg->_shm_ptr = (const uint8_t*)resolved_ptr;
    msg->_loaned_data = NULL;
    msg->_loaned_release = NULL;
    msg->_loaned_release_ctx = NULL;

    int gate = bus_qos_gate(bus, ti, resolved_topic);
    if (gate != 0) {
        msg_pool_push(&bus->pool, msg);
        bus_topic_unpin(bus, ti);
        bus_loan_settle(bus, loan_slot, false);
        bus_api_leave(bus);
        return gate;
    }
    int ret = bus_enqueue(bus, msg, ti, resolved_topic, msg_ts);
    if (ret != 0) msg_pool_push(&bus->pool, msg);
    bus_topic_unpin(bus, ti);
    bus_loan_settle(bus, loan_slot, ret == 0);
    bus_api_leave(bus);
    return ret;
}
