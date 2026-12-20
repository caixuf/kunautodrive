/**
 * discovery.c — UDP 组播服务发现实现 (FlowEngine Phase 3)
 *
 * R13 beacon 签名（用户 2026-12-19 拍板 env-only 同钥
 * 域分离）：配 FLOW_NET_AUTH_PSK 时发 v2 签名 beacon
 * 并只收 v2；未配只收 v1。混部即分区，须全队同升级
 * 同配钥。契约全文见 discovery.h。
 */
/* rand_s 声明由 _CRT_RAND_S 门控，须在 <stdlib.h> 前
 * 定义。CMake 构建下 platform_compat.h 被 -include
 * 抢先 include 了 stdlib.h，门控定义在那边（见其
 * 注释）；此处保留给无 force-include 的直编路径。 */
#if defined(_WIN32) && !defined(_CRT_RAND_S)
#define _CRT_RAND_S
#endif

#include "discovery.h"
#include "discovery_internal.h"
#include "ipc_channel.h"
#include "error_codes.h"
#include "clock_service.h"
#include "net_auth_c.h"
#include <cjson/cJSON.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <stdatomic.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <errno.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#include <math.h>

/* ── 协议常量 ─────────────────────────────────────────────── */

#define DISC_MAGIC      0x43524944u  /* "DISC" in LE */
#define DISC_VERSION_UNSIGNED 1
#define DISC_VERSION_SIGNED   2
/* v2 尾部：boot_id(8B BE)+seq(8B BE)+HMAC-SHA256(32B)。
 * HMAC 覆盖 "kun-disc-auth-v1/beacon\0" || 整包此前
 * 全部字节（magic..crc||boot_id||seq）；签名钥为域
 * 分离子钥 HMAC(PSK,"kun-disc-auth-v1/key")，与 TCP
 * 挑战-应答（kun-net-auth-v1 域）域分离，同 PSK 不跨
 * 协议复用证明。 */
#define DISC_AUTH_TAIL_SIZE 48u
#define DISC_AUTH_KEY_DOMAIN "kun-disc-auth-v1/key"
#define DISC_AUTH_BEACON_DOMAIN "kun-disc-auth-v1/beacon"
#define DISC_PSK_MIN_LEN KUN_NET_AUTH_PSK_MIN_LEN
#define DISC_PSK_MAX_LEN KUN_NET_AUTH_PSK_MAX_LEN
/* 防重放缓存：至多 128 个 (name,pid) 身份，每身份记
 * 当前 boot 的最大 seq、已见最大 boot 代际序 + 最近
 * 8 个旧 boot 墓碑（每座墓碑带该代已见最大 seq）。
 * boot_id 为代际有序标识（发送方墙钟毫秒高位 + 随机
 * 低位，见 disc_make_boot_id）：比已见最大代际更旧
 * 的包在当前代活跃期（最近一个节点超时窗内有接受
 * 包）一律拒绝——捕获的旧代包流逐包翻不回拓扑、旧
 * 代 GOODBYE 杀不了当前代（R15 收翻回无阻尼）；当
 * 前代静默超过节点超时窗后才允许旧代切换（墙钟回
 * 拨后重启的恢复路径），且已见最大代际不回退，最
 * 新代回来即翻回、旧代随即再被拒，乒乓至多每静默
 * 窗一次。活跃/保留期时钟与代际切换只在拓扑接受
 * 该包后提交（R16）：身份冲突/拓扑满被拒、未匹配
 * GOODBYE、QUERY 只消费 seq，不刷新时钟、不切换
 * 代际，捕获冲突包流续不了活跃窗、未来代冲突包
 * 锁不死当前代。身份淘汰只选非存活且保留期时钟
 * 已满 120s 的身份；保留期时钟只在拓扑接受包时
 * 刷新，拓扑外身份持续刷新包也延长不了（R15 收
 * 洪水刷新堵准入）。新身份准入公平（R16/R17）：末
 * 16 槽为保留份额，只给来源已占 <48 身份的
 * HELLO/HEARTBEAT 新身份，超份额来源重试/排到
 * 等待队列最老也不得占用空保留槽（R17 收等待例
 * 外绕份额）；保留区未满时超份额最老等待者改走
 * 淘汰终局（R18）：淘汰已满保留期的非存活身份
 * 准入、占用数不变，空保留槽仍留给份额内新来
 * 源，等待不因缓存未满而无终局。缓存满时可淘
 * 汰槽同样按 HELLO/HEARTBEAT 等待队列 FIFO 分
 * 配，轮换新身份
 * 不得插队抢占等待中的合法新节点（等待须靠心跳
 * 刷新、15s 无尝试过期，单来源至多 8 个等待者）；
 * 无可淘汰者时新身份包拒绝计数、已知身份不受影
 * 响。地平线有限：身份被淘汰或
 * 接收方重启后首见古包仍可能被当新包（幽灵靠节点
 * 超时自愈）。口径全文见 discovery.h。 */
#define DISC_REPLAY_MAX_IDENTITIES 128
#define DISC_REPLAY_TOMBSTONE_BOOTS 8
#define DISC_REPLAY_EVICT_MIN_AGE_MS 120000ULL
#define DISC_REPLAY_RESERVE_IDENTITIES 16
#define DISC_REPLAY_FAIR_SOURCE_MAX 48
#define DISC_REPLAY_PENDING_MAX 64
#define DISC_REPLAY_PENDING_PER_SOURCE_MAX 8
#define DISC_REPLAY_PENDING_EXPIRY_MS 15000ULL
#define DISC_MSG_HELLO      0
#define DISC_MSG_HEARTBEAT  1
#define DISC_MSG_GOODBYE    2
#define DISC_MSG_QUERY      3

/* ── 简易 CRC32 ──────────────────────────────────────────── */

static uint32_t crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int j = 0; j < 8; j++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0);
    }
    return ~crc;
}

/* ══════════════════════════════════════════════════════════ */
/* 内部结构                                                   */
/* ══════════════════════════════════════════════════════════ */

/* 防重放缓存条目（topo_mutex 保护，与拓扑同锁：淘汰
 * 判定要看身份是否存活，拆锁会有竞态窗）。 */
struct DiscReplayEntry {
    bool     used;
    char     name[DISC_NODE_NAME_LEN];
    uint32_t pid;
    uint64_t boot_id;      /* 当前代 */
    uint64_t max_seq;      /* 当前代已见最大 seq */
    uint64_t max_boot_id;  /* 已见最大代际序（不回退） */
    /* 旧代墓碑（按入墓顺序旧→新）：带该代已见最大
     * seq，供静默窗后旧代切换与最新代翻回时判定
     * seq 是否真前进，见 disc_replay_check。 */
    struct {
        uint64_t boot_id;
        uint64_t max_seq;
    } tombstones[DISC_REPLAY_TOMBSTONE_BOOTS];
    uint32_t tombstone_count;
    uint64_t last_seen_ms; /* 最后一次拓扑接受包的时刻
                        * （0=从未被拓扑接受，R16） */
    /* 淘汰保留期时钟：身份首次入缓存或最后一次在拓
     * 扑存活状态下接受包的时刻。拓扑外（满/冲突被
     * 拒、已死亡）身份的接受包不刷新它，持续刷新堵
     * 不住新身份准入超过保留期。 */
    uint64_t retention_base_ms;
    uint32_t src_ipv4; /* 准入来源（recvaddr）；拓扑接受
                        * 复活换 IP 时更新，冲突包不改。
                        * 准入公平份额按此计数（R16）。 */
};

/* 新身份等待者（R16 准入公平）：缓存满/保留份额不
 * 合资格时 HELLO/HEARTBEAT 新身份登记等待，可
 * 淘汰槽按登记顺序 FIFO 分配，轮换新身份不得插队。
 * 靠后续心跳尝试刷新，15s 无尝试过期；单来源至多
 * 8 个，防单来源预填队列。topo_mutex 保护。 */
struct DiscPendingIdentity {
    bool     used;
    char     name[DISC_NODE_NAME_LEN];
    uint32_t pid;
    uint32_t src_ipv4;
    uint64_t boot_id;
    uint64_t max_seq;      /* 等待期间已见最大 seq（防同包重放刷新） */
    uint64_t order;        /* 登记序号，FIFO 序 */
    uint64_t last_attempt_ms;
    uint32_t attempts;
};

struct DiscoveryManager {
    /* 本节点信息 */
    char     my_name[DISC_NODE_NAME_LEN];
    uint32_t my_pid;
    uint8_t  my_capabilities;
    TopicAdvert my_topics[DISC_MAX_TOPICS_PER_NODE];
    uint32_t my_topic_count;
    uint16_t unicast_port;       /* 业务 TCP Transport 监听端口，0 = 未启用 */

    /* 拓扑 */
    TopologyGraph topology;
    pthread_mutex_t topo_mutex;

    /* 网络 */
    int      sock_fd;
    struct sockaddr_in mcast_addr;
    bool     running;
    pthread_mutex_t stop_mutex;   /**< 配合 stop_cv 实现可取消等待 */
    pthread_cond_t  stop_cv;     /**< beacon 线程可取消等待的条件变量 */

    /* 线程 */
    pthread_t beacon_thread;
    pthread_t recv_thread;
    /* 组播加入单独走这条线程。IP_ADD_MEMBERSHIP 要拿 rtnl_lock；
     * WSL2 上一旦有 ss/ip 卡在 rtnetlink_rcv_msg，调用线程会进 D 状态
     * 再也不返回，demo.sh 的 flow_launcher 就停在 discovery_create，
     * 一个节点都加载不了。加入最多少等 300ms，没完成也继续启动。 */
    pthread_t mcast_thread;
    int       mcast_thread_live;
    atomic_int mcast_done;

    /* IPC channel creation outcome counters (R3 general):
     * degraded opens are visible in stats via
     * discovery_ipc_stats(), not only in stderr logs. */
    atomic_int ipc_channels_created;
    atomic_int ipc_channels_degraded;


    atomic_uint_fast64_t rejected_packets;  /* 畸形/不合规 beacon 拒绝计数 */
    atomic_uint_fast64_t rate_limited_packets; /* HELLO/QUERY 限速丢弃 */
    atomic_uint_fast64_t auth_rejected_packets; /* 混部版本/HMAC 验不过 */
    atomic_uint_fast64_t replay_rejected_packets; /* seq 不增/旧 boot 重放 */

    /* R13 beacon 签名（env-only，create 时定死不换钥）：
     * auth_enabled 时只发/只收 v2。auth_key 为域分离
     * 子钥（不存 PSK 原文）；boot_id 本进程代际有序
     * 标识（墙钟毫秒高位 + 随机低位）；auth_seq 每发
     * 一包单调递增（原子，多线程
     * serialize 并发安全）。 */
    bool     auth_enabled;
    uint8_t  auth_key[32];
    uint64_t boot_id;
    atomic_uint_fast64_t auth_seq;

    struct DiscReplayEntry replay_cache[DISC_REPLAY_MAX_IDENTITIES];
    struct DiscPendingIdentity
        replay_pending[DISC_REPLAY_PENDING_MAX];
    uint64_t replay_pending_counter;

    /* 回调：cb_mutex 串行化 set 与 invoke，destroy 注销后
     * 保证无回调在跑（防 transport 回调 UAF，R2） */
    TopologyChangeCallback change_cb;
    void*                  change_user_data;
    pthread_mutex_t         cb_mutex;

    /* per-source 回复限速表（HELLO/QUERY 反射面，R2） */
    struct {
        uint32_t ip;
        uint64_t window_start_ms;
        int      hello_replies;
        int      query_replies;
    } rate_table[64];
    pthread_mutex_t rate_mutex;
};

/* monotonic 毫秒（限速窗口用，不受仿真时钟影响） */
static uint64_t disc_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL +
           (uint64_t)ts.tv_nsec / 1000000ULL;
}

#define DISC_REPLY_RATE_LIMIT_PER_SEC 5

/* 强随机字节（boot_id 用）：取不到即失败，配钥时
 * create fail-closed，不用弱随机冒充代际标识。 */
static bool disc_random_bytes(uint8_t* out, size_t len) {
#if defined(_WIN32)
    size_t got = 0;
    while (got < len) {
        unsigned int v = 0;
        if (rand_s(&v) != 0) return false;
        size_t chunk = len - got < sizeof(v) ? len - got : sizeof(v);
        memcpy(out + got, &v, chunk);
        got += chunk;
    }
    return true;
#elif defined(__linux__)
    size_t got = 0;
    while (got < len) {
        ssize_t n = getrandom(out + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        got += (size_t)n;
    }
    return true;
#elif defined(__APPLE__) || defined(__FreeBSD__) || \
      defined(__OpenBSD__) || defined(__NetBSD__)
    arc4random_buf(out, len);
    return true;
#else
    (void)out; (void)len;
    return false;
#endif
}

/* 代际有序 boot_id（R15）：高位墙钟毫秒、低 20 位强
 * 随机。同一身份重启后 boot_id 严格大于上一代（进
 * 程重启跨毫秒为常态；同毫秒重启随机低位定序，极
 * 小概率更小，此时接收方在当前代静默超节点超时窗
 * 后放行切换，见 disc_replay_check）。墙钟回拨同
 * 理靠静默窗恢复，不永久锁死。强随机取不到即失败，
 * 配钥 create fail-closed，不用弱随机冒充。 */
#define DISC_BOOT_EPOCH_SHIFT 20
#define DISC_BOOT_RANDOM_MASK ((1ULL << DISC_BOOT_EPOCH_SHIFT) - 1ULL)
static bool disc_make_boot_id(uint64_t* out) {
    uint8_t bytes[8];
    if (!disc_random_bytes(bytes, sizeof(bytes))) return false;
    uint64_t rnd = 0;
    for (int i = 0; i < 8; i++) rnd = (rnd << 8) | bytes[i];
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ms = (uint64_t)ts.tv_sec * 1000ULL +
                  (uint64_t)ts.tv_nsec / 1000000ULL;
    if (ms == 0 || ms >= (1ULL << 44)) {
        *out = rnd ? rnd : 1;
        return true;
    }
    *out = (ms << DISC_BOOT_EPOCH_SHIFT) |
           (rnd & DISC_BOOT_RANDOM_MASK);
    if (*out == 0) *out = 1;
    return true;
}

static void disc_put_be64(uint8_t* out, uint64_t v) {
    for (int i = 7; i >= 0; i--) {
        out[i] = (uint8_t)(v & 0xffu);
        v >>= 8;
    }
}

static uint64_t disc_get_be64(const uint8_t* in) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | in[i];
    return v;
}

/* per-source 限速：同一源 IP 每秒 HELLO/QUERY 回复各至多
 * 5 次，超限丢弃并计数（防反射放大/printf 洪水，R2）。 */
static bool disc_reply_rate_ok(DiscoveryManager* dm, uint32_t src_ip,
                               bool is_query) {
    uint64_t now = disc_monotonic_ms();
    bool ok = false;
    pthread_mutex_lock(&dm->rate_mutex);
    int slot = -1, empty = -1, oldest = 0;
    for (int i = 0; i < 64; i++) {
        if (dm->rate_table[i].ip == src_ip) { slot = i; break; }
        if (dm->rate_table[i].ip == 0 && empty < 0) empty = i;
        if (dm->rate_table[i].window_start_ms <
            dm->rate_table[oldest].window_start_ms) oldest = i;
    }
    if (slot < 0) {
        slot = empty >= 0 ? empty : oldest;
        dm->rate_table[slot].ip = src_ip;
        dm->rate_table[slot].window_start_ms = now;
        dm->rate_table[slot].hello_replies = 0;
        dm->rate_table[slot].query_replies = 0;
    }
    if (now - dm->rate_table[slot].window_start_ms >= 1000) {
        dm->rate_table[slot].window_start_ms = now;
        dm->rate_table[slot].hello_replies = 0;
        dm->rate_table[slot].query_replies = 0;
    }
    int* count = is_query ? &dm->rate_table[slot].query_replies
                          : &dm->rate_table[slot].hello_replies;
    if (*count < DISC_REPLY_RATE_LIMIT_PER_SEC) {
        (*count)++;
        ok = true;
    }
    pthread_mutex_unlock(&dm->rate_mutex);
    if (!ok) atomic_fetch_add(&dm->rate_limited_packets, 1);
    return ok;
}

/* 回调调用收口（R2）：graph 传堆副本（旧传 &dm->topology
 * 裸指针，锁外回调读到撕裂图），cb_mutex 串行化 set/invoke。
 * 锁序 cb_mutex -> topo_mutex；调用方不得持 topo_mutex。 */
static void disc_invoke_change_cb(DiscoveryManager* dm,
                                  const NodeInfo* changed, bool joined) {
    pthread_mutex_lock(&dm->cb_mutex);
    if (!dm->change_cb) {
        pthread_mutex_unlock(&dm->cb_mutex);
        return;
    }
    TopologyGraph* copy = (TopologyGraph*)malloc(sizeof(TopologyGraph));
    if (!copy) {
        pthread_mutex_unlock(&dm->cb_mutex);
        return;
    }
    pthread_mutex_lock(&dm->topo_mutex);
    memcpy(copy, &dm->topology, sizeof(TopologyGraph));
    pthread_mutex_unlock(&dm->topo_mutex);
    NodeInfo node_copy = *changed;
    dm->change_cb(copy, &node_copy, joined, dm->change_user_data);
    free(copy);
    pthread_mutex_unlock(&dm->cb_mutex);
}

/* ══════════════════════════════════════════════════════════ */
/* 序列化/反序列化 Beacon                                      */
/* ══════════════════════════════════════════════════════════ */

/* beacon 线上固定部分：magic4+ver1+type1+name64+pid4+caps1+tcount2
 * = 77，尾部 ipv4(4)+port(2)+crc(4) = 10；v2 再加
 * boot_id(8)+seq(8)+HMAC(32) = 48。 */
#define DISC_BEACON_FIXED_SIZE 87u
_Static_assert(DISC_BEACON_FIXED_SIZE + DISC_AUTH_TAIL_SIZE +
               DISC_MAX_TOPICS_PER_NODE * sizeof(TopicAdvert) <=
               DISC_BEACON_MAX_SIZE,
               "beacon buffer must hold DISC_MAX_TOPICS_PER_NODE topics");

static int serialize_beacon(uint8_t* buf, size_t buf_size,
                            uint8_t msg_type, DiscoveryManager* dm) {
    /* 先在锁内快照 topics：advertise 持 topo_mutex 改 my_topics，
     * 无锁读会撕裂。快照后组包不再持锁。 */
    TopicAdvert topics[DISC_MAX_TOPICS_PER_NODE];
    pthread_mutex_lock(&dm->topo_mutex);
    uint32_t tcount32 = dm->my_topic_count;
    if (tcount32 > DISC_MAX_TOPICS_PER_NODE)
        tcount32 = DISC_MAX_TOPICS_PER_NODE;
    memcpy(topics, dm->my_topics, tcount32 * sizeof(TopicAdvert));
    pthread_mutex_unlock(&dm->topo_mutex);

    /* 容量不够显式失败：旧实现写满截断 topic 却照写 tcount，
     * 接收方按 tcount 校验必拒，节点静默不可发现。 */
    size_t need = DISC_BEACON_FIXED_SIZE +
                  tcount32 * sizeof(TopicAdvert) +
                  (dm->auth_enabled ? DISC_AUTH_TAIL_SIZE : 0);
    if (buf_size < need) return ERR_OVERFLOW;

    size_t off = 0;
    uint32_t magic = DISC_MAGIC;
    memcpy(buf + off, &magic, 4); off += 4;
    buf[off++] = dm->auth_enabled ? DISC_VERSION_SIGNED
                                  : DISC_VERSION_UNSIGNED;
    buf[off++] = msg_type;
    memcpy(buf + off, dm->my_name, DISC_NODE_NAME_LEN); off += DISC_NODE_NAME_LEN;
    memcpy(buf + off, &dm->my_pid, 4); off += 4;
    buf[off++] = dm->my_capabilities;

    /* topics snapshot taken under topo_mutex at entry (04; same
     * critical-section discipline as 16 R12) and capacity checked
     * upfront with ERR_OVERFLOW - no truncated-tcount beacon. */
    uint16_t tcount = (uint16_t)tcount32;
    memcpy(buf + off, &tcount, 2); off += 2;
    for (uint16_t i = 0; i < tcount; i++) {
        memcpy(buf + off, &topics[i], sizeof(TopicAdvert));
        off += sizeof(TopicAdvert);
    }

    /* IP + port (placeholder for now) */
    uint32_t ip = 0; /* will be filled by receiver from recvaddr */
    memcpy(buf + off, &ip, 4); off += 4;
    pthread_mutex_lock(&dm->stop_mutex);
    uint16_t port = htons(dm->unicast_port);
    pthread_mutex_unlock(&dm->stop_mutex);
    memcpy(buf + off, &port, 2); off += 2;

    /* CRC32 (over everything except magic) */
    uint32_t crc = crc32(buf + 4, off - 4);
    memcpy(buf + off, &crc, 4); off += 4;

    if (dm->auth_enabled) {
        /* seq 单调递增，溢出即显式失败不回绕（回绕会让
         * 新包与古包同 seq，防重放口径崩塌）。发包失败
         * 也消耗 seq，跳号无妨。 */
        uint64_t prev = atomic_fetch_add(&dm->auth_seq, 1);
        if (prev >= UINT64_MAX - 1) {
            atomic_store(&dm->auth_seq, UINT64_MAX);
            return ERR_OVERFLOW;
        }
        uint64_t seq = prev + 1;
        disc_put_be64(buf + off, dm->boot_id); off += 8;
        disc_put_be64(buf + off, seq); off += 8;
        uint8_t mac[32];
        kun_net_auth_hmac_sha256_2(
            dm->auth_key, sizeof(dm->auth_key),
            (const uint8_t*)DISC_AUTH_BEACON_DOMAIN,
            sizeof(DISC_AUTH_BEACON_DOMAIN), /* 含 NUL 分隔 */
            buf, off, mac);
        memcpy(buf + off, mac, 32); off += 32;
    }

    return (int)off;
}

int discovery_serialize_beacon(DiscoveryManager* dm, uint8_t msg_type,
                               uint8_t* buf, size_t buf_size) {
    if (!dm || !buf) return ERR_INVALID_PARAM;
    if (msg_type > DISC_MSG_QUERY) return ERR_INVALID_PARAM;
    return serialize_beacon(buf, buf_size, msg_type, dm);
}

/* 字符串字段必须在定长内 NUL 结尾、非空（可选）、可打印。
 * 对端可控字节直接进 strcmp/printf/cJSON，不终止即越界读。 */
static bool disc_str_valid(const char* str, size_t cap, bool allow_empty) {
    size_t len = 0;
    while (len < cap && str[len] != '\0') {
        unsigned char c = (unsigned char)str[len];
        if (c < 0x20 || c == 0x7f) return false;
        len++;
    }
    if (len == cap) return false;          /* 无 NUL 结尾 */
    if (len == 0 && !allow_empty) return false;
    return true;
}

#define DISC_CAPS_KNOWN_MASK \
    (CAP_PUBLISHER | CAP_SUBSCRIBER | CAP_SERVICE | CAP_FUSION)

int discovery_deserialize_beacon_ex(const uint8_t* buf, size_t len,
                                    uint8_t* msg_type, NodeInfo* node,
                                    DiscoveryBeaconAuth* auth) {
    if (!buf || !msg_type || !node) return ERR_INVALID_PARAM;
    if (len < DISC_BEACON_FIXED_SIZE) return ERR_INVALID_PARAM;
    if (auth) memset(auth, 0, sizeof(*auth));

    uint32_t magic;
    memcpy(&magic, buf, 4);
    if (magic != DISC_MAGIC) return ERR_INVALID_PARAM;

    size_t off = 4;
    uint8_t ver = buf[off++];
    if (ver != DISC_VERSION_UNSIGNED && ver != DISC_VERSION_SIGNED)
        return ERR_INVALID_PARAM;
    *msg_type = buf[off++];
    if (*msg_type > DISC_MSG_QUERY) return ERR_INVALID_PARAM;

    memset(node, 0, sizeof(*node));
    memcpy(node->name, buf + off, DISC_NODE_NAME_LEN);
    off += DISC_NODE_NAME_LEN;
    if (!disc_str_valid(node->name, DISC_NODE_NAME_LEN, false))
        return ERR_INVALID_PARAM;

    memcpy(&node->pid, buf + off, 4); off += 4;
    if (node->pid == 0) return ERR_INVALID_PARAM;
    node->capabilities = buf[off++];
    if (node->capabilities & ~DISC_CAPS_KNOWN_MASK)
        return ERR_INVALID_PARAM;

    uint16_t tcount;
    memcpy(&tcount, buf + off, 2); off += 2;
    /* 超限直接拒绝，不钳制：钳制会让长度口径与发送方分叉。 */
    if (tcount > DISC_MAX_TOPICS_PER_NODE) return ERR_INVALID_PARAM;

    /* 精确长度：旧校验只预留 CRC 的 4 字节，尾部实际还要读
     * ipv4(4)+port(2)+crc(4)=10，截断包越界读 6 字节。
     * 现在要求整包长度与 tcount 严格自洽，尾随字节也拒绝。 */
    size_t expected = DISC_BEACON_FIXED_SIZE +
                      (size_t)tcount * sizeof(TopicAdvert) +
                      (ver == DISC_VERSION_SIGNED
                           ? DISC_AUTH_TAIL_SIZE : 0);
    if (len != expected) return ERR_INVALID_PARAM;

    node->topic_count = tcount;
    for (uint16_t i = 0; i < tcount; i++) {
        memcpy(&node->topics[i], buf + off, sizeof(TopicAdvert));
        off += sizeof(TopicAdvert);
        TopicAdvert* ta = &node->topics[i];
        if (!disc_str_valid(ta->topic, DISC_TOPIC_NAME_LEN, false))
            return ERR_INVALID_PARAM;
        if (ta->capabilities & ~DISC_CAPS_KNOWN_MASK)
            return ERR_INVALID_PARAM;
        if (!isfinite(ta->frequency_hz) || ta->frequency_hz < 0.0)
            return ERR_INVALID_PARAM;
    }

    memcpy(&node->ipv4_address, buf + off, 4); off += 4;
    uint16_t wire_port;
    memcpy(&wire_port, buf + off, 2); off += 2;
    node->unicast_port = ntohs(wire_port);

    /* Verify CRC32 (covers everything after the 4-byte magic).
     * CRC 只防随机损坏，不是认证（见 discovery.h 信任契约）。 */
    uint32_t received_crc;
    memcpy(&received_crc, buf + off, 4);
    uint32_t computed_crc = crc32(buf + 4, off - 4);
    if (received_crc != computed_crc) {
        return ERR_INVALID_PARAM;
    }
    off += 4;

    if (auth) auth->version = ver;
    if (ver == DISC_VERSION_SIGNED) {
        uint64_t boot_id = disc_get_be64(buf + off); off += 8;
        uint64_t seq = disc_get_be64(buf + off); off += 8;
        /* boot_id/seq 为 0 不是合法代际/序号（发送方从
         * 1 起、boot 随机非零），结构层直接拒绝。 */
        if (boot_id == 0 || seq == 0) return ERR_INVALID_PARAM;
        if (auth) {
            auth->boot_id = boot_id;
            auth->seq = seq;
            auth->signed_len = len - 32;
            memcpy(auth->hmac, buf + off, 32);
        }
    }

    node->alive = true;
    return 0;
}

int discovery_deserialize_beacon(const uint8_t* buf, size_t len,
                                 uint8_t* msg_type, NodeInfo* node) {
    /* 结构解析 only：v2 在此不验签，验签在
     * discovery_handle_packet（须持 dm 的子钥）。 */
    return discovery_deserialize_beacon_ex(buf, len, msg_type,
                                           node, NULL);
}

/* ══════════════════════════════════════════════════════════ */
/* 拓扑更新                                                   */
/* ══════════════════════════════════════════════════════════ */

/* 返回 0 = 已入拓扑；-1 = 拓扑已满未入（调用方不得假报
 * joined）；-2 = 身份冲突（存活节点同 name+pid 异源 IP，
 * 疑似 HELLO 劫持，拒绝覆盖，R2）。
 * is_new = 首次出现；revived = 已知节点由死转活。 */
static int topology_update(DiscoveryManager* dm, const NodeInfo* node,
                           bool* is_new, bool* revived) {
    *is_new = false;
    *revived = false;
    pthread_mutex_lock(&dm->topo_mutex);

    /* Find existing or create new */
    int idx = -1;
    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        if (strcmp(dm->topology.nodes[i].name, node->name) == 0 &&
            dm->topology.nodes[i].pid == node->pid) {
            idx = (int)i;
            break;
        }
    }

    if (idx < 0) {
        /* New node */
        if (dm->topology.node_count >= DISC_MAX_NODES) {
            pthread_mutex_unlock(&dm->topo_mutex);
            return -1;
        }
        idx = (int)dm->topology.node_count++;
        *is_new = true;
    } else if (dm->topology.nodes[idx].alive &&
               ((dm->topology.nodes[idx].ipv4_address != 0 &&
                 dm->topology.nodes[idx].ipv4_address != node->ipv4_address) ||
                dm->topology.nodes[idx].unicast_port != node->unicast_port)) {
        /* 身份绑定（R2 IP + R3 端口）：存活节点 IP/unicast_port
         * 不得被同 name+pid 的 beacon 覆盖——旧实现整表覆盖，
         * 伪造 HELLO 即可把已有节点改指向攻击者（同 IP 异
         * 端口同样能改连接目标/给死节点续命），GOODBYE 绑定
         * 反而保护劫持者。合法重启 pid 必变；换 IP/端口
         * 等节点超时/死亡后复活路径接受（最迟
         * DISC_NODE_TIMEOUT_MS）。topics/caps 存活期更新
         * 仍放行（节点运行期 advertise 新 topic 是常态）。 */
        pthread_mutex_unlock(&dm->topo_mutex);
        return -2;
    }

    if (idx >= 0 && !*is_new && !dm->topology.nodes[idx].alive)
        *revived = true;
    dm->topology.nodes[idx] = *node;
    dm->topology.nodes[idx].last_heartbeat_us = clock_now_us() / 1000ULL;

    /* Update relations: mark pub/sub matches between nodes */
    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        if (i == (uint32_t)idx) continue;
        /* Check if node i publishes something that node idx subscribes to */
        for (uint32_t ai = 0; ai < dm->topology.nodes[i].topic_count; ai++) {
            for (uint32_t aj = 0; aj < dm->topology.nodes[idx].topic_count; aj++) {
                if (strcmp(dm->topology.nodes[i].topics[ai].topic,
                           dm->topology.nodes[idx].topics[aj].topic) == 0) {
                    if ((dm->topology.nodes[i].topics[ai].capabilities & CAP_PUBLISHER) &&
                        (dm->topology.nodes[idx].topics[aj].capabilities & CAP_SUBSCRIBER)) {
                        dm->topology.relation[i][idx] |= 0x01; /* pub/sub */
                    }
                }
            }
        }
    }

    pthread_mutex_unlock(&dm->topo_mutex);
    return 0;
}

/* ══════════════════════════════════════════════════════════ */
/* 超时检测                                                   */
/* ══════════════════════════════════════════════════════════ */

static void check_timeouts(DiscoveryManager* dm) {
    uint64_t now = clock_now_us() / 1000ULL;
    NodeInfo* dead = NULL;
    int dead_count = 0;
    pthread_mutex_lock(&dm->topo_mutex);

    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        NodeInfo* n = &dm->topology.nodes[i];
        if (n->alive && (now - n->last_heartbeat_us) > DISC_NODE_TIMEOUT_MS) {
            n->alive = false;
            printf("[discovery:%s] node '%s' (pid=%u) timed out\n",
                   dm->my_name, n->name, n->pid);
            if (!dead)
                dead = (NodeInfo*)malloc(sizeof(NodeInfo) * DISC_MAX_NODES);
            if (dead) dead[dead_count++] = *n;
        }
    }

    pthread_mutex_unlock(&dm->topo_mutex);
    /* 锁外回调（graph 副本，见 disc_invoke_change_cb） */
    for (int i = 0; i < dead_count; i++)
        disc_invoke_change_cb(dm, &dead[i], false);
    free(dead);
}

/* ══════════════════════════════════════════════════════════ */
/* 网络线程                                                   */
/* ══════════════════════════════════════════════════════════ */

static void* beacon_thread_fn(void* arg) {
    DiscoveryManager* dm = (DiscoveryManager*)arg;
    uint8_t buf[DISC_BEACON_MAX_SIZE];

    /* Send initial HELLO */
    int len = serialize_beacon(buf, sizeof(buf), DISC_MSG_HELLO, dm);
    if (len > 0)
        sendto(dm->sock_fd, buf, (size_t)len, 0,
               (const struct sockaddr*)&dm->mcast_addr, sizeof(dm->mcast_addr));

    /* 用条件变量定时等待而非 usleep：discovery_stop 发信号后能立即退出。
     * Windows winpthread 上绝对时间 CLOCK 与 cond 时钟偶发不一致时，
     * timedwait 可能永不返回；因此额外用短片 usleep 兜底，并在每片后
     * 复查 running（stop 置 false 后最多约 50ms 退出）。 */
    while (dm->running) {
#if defined(_WIN32)
        for (int w = 0; dm->running && w < DISC_HEARTBEAT_MS; w += 50)
            usleep(50000);
        if (!dm->running) break;
#else
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t ns = (uint64_t)ts.tv_nsec
                    + (uint64_t)DISC_HEARTBEAT_MS * 1000000ULL;
        ts.tv_sec  += (time_t)(ns / 1000000000ULL);
        ts.tv_nsec  = (long)(ns % 1000000000ULL);

        pthread_mutex_lock(&dm->stop_mutex);
        int rc = 0;
        while (dm->running && rc != ETIMEDOUT)
            rc = pthread_cond_timedwait(&dm->stop_cv, &dm->stop_mutex, &ts);
        pthread_mutex_unlock(&dm->stop_mutex);
        if (!dm->running) break;
#endif

        /* Send HEARTBEAT */
        len = serialize_beacon(buf, sizeof(buf), DISC_MSG_HEARTBEAT, dm);
        if (len > 0)
            sendto(dm->sock_fd, buf, (size_t)len, 0,
                   (const struct sockaddr*)&dm->mcast_addr, sizeof(dm->mcast_addr));

        /* Check for dead nodes */
        check_timeouts(dm);
    }
    return NULL;
}

/* 墓碑入账：旧代带已见最大 seq，供静默窗切换/
 * 翻回时判定 seq 是否真前进。 */
static void disc_tombstone_push(struct DiscReplayEntry* e,
                                uint64_t boot_id, uint64_t max_seq) {
    if (e->tombstone_count == DISC_REPLAY_TOMBSTONE_BOOTS) {
        memmove(&e->tombstones[0], &e->tombstones[1],
                (DISC_REPLAY_TOMBSTONE_BOOTS - 1) *
                    sizeof(e->tombstones[0]));
        e->tombstone_count--;
    }
    e->tombstones[e->tombstone_count].boot_id = boot_id;
    e->tombstones[e->tombstone_count].max_seq = max_seq;
    e->tombstone_count++;
}

/* 身份在拓扑中是否存活（调用方持 topo_mutex）。 */
static bool disc_identity_alive_locked(const DiscoveryManager* dm,
                                       const char* name,
                                       uint32_t pid) {
    for (uint32_t j = 0; j < dm->topology.node_count; j++) {
        if (dm->topology.nodes[j].alive &&
            dm->topology.nodes[j].pid == pid &&
            strcmp(dm->topology.nodes[j].name, name) == 0)
            return true;
    }
    return false;
}

/* 拓扑接受后记账（R16）：活跃时钟（静默窗）与保留
 * 期时钟只在拓扑真正接受该包（HELLO/HEARTBEAT 入
 * 表更新、GOODBYE 匹配踢人）后刷新。身份冲突/拓
 * 扑满被拒、未匹配 GOODBYE、QUERY 只消费 seq（见
 * disc_replay_check），不刷新时钟——捕获的冲突包
 * 流续不了当前代活跃窗，静默窗恢复不被推迟。 */
static void disc_replay_touch(struct DiscReplayEntry* e,
                              uint64_t now) {
    e->last_seen_ms = now;
    e->retention_base_ms = now;
}

/* 切换当前代：被顶替的当前代入墓碑带已见最大 seq；
 * incoming 若在墓碑中先摘除。max_boot_id 由调用方
 * 按代际序维护（新代抬高、旧代静默切换不回退）。
 * 只在拓扑接受后调用（disc_replay_apply_accepted）：
 * 未来代冲突包不切换、不抬 max_boot_id，合法当前
 * 代不被锁死（R16）。 */
static void disc_replay_switch(struct DiscReplayEntry* e,
                               uint64_t boot_id, uint64_t seq) {
    for (uint32_t i = 0; i < e->tombstone_count; i++) {
        if (e->tombstones[i].boot_id == boot_id) {
            memmove(&e->tombstones[i], &e->tombstones[i + 1],
                    (e->tombstone_count - i - 1) *
                        sizeof(e->tombstones[0]));
            e->tombstone_count--;
            break;
        }
    }
    disc_tombstone_push(e, e->boot_id, e->max_seq);
    e->boot_id = boot_id;
    e->max_seq = seq;
}

/* 非当前代 seq 消费记账：更新/新建该代墓碑的已见
 * 最大 seq，使同一包重放必被拒绝，即使该包被拓扑
 * 拒绝或旧代活跃期拒绝。无墓碑的古代且不合资格
 * 时不新建（防捕获古代流逐个挤掉真墓碑），其重放
 * 在活跃期仍被代际判定拒绝。调用方持 topo_mutex。 */
static void disc_tombstone_consume(struct DiscReplayEntry* e,
                                   uint64_t boot_id, uint64_t seq,
                                   bool create_if_absent) {
    for (uint32_t i = 0; i < e->tombstone_count; i++) {
        if (e->tombstones[i].boot_id == boot_id) {
            if (seq > e->tombstones[i].max_seq)
                e->tombstones[i].max_seq = seq;
            return;
        }
    }
    if (create_if_absent)
        disc_tombstone_push(e, boot_id, seq);
}

static int disc_tombstone_index(const struct DiscReplayEntry* e,
                                uint64_t boot_id) {
    for (uint32_t i = 0; i < e->tombstone_count; i++)
        if (e->tombstones[i].boot_id == boot_id) return (int)i;
    return -1;
}

/* ── 新身份准入公平（R16/R17）─────────────────────
 * 末 DISC_REPLAY_RESERVE_IDENTITIES 槽为保留份额：
 * 只给来源已占 < DISC_REPLAY_FAIR_SOURCE_MAX 身份
 * 的 HELLO/HEARTBEAT 新身份。超份额来源的新身份
 * 先被拒登记等待、下一 seq 重试也不得凭等待队列
 * 最老者例外占用空保留槽（R17：例外通道不设份
 * 额等于份额不存在，HELLO 洪水逐身份重试曾逐个
 * 填满 128）；QUERY/GOODBYE 新身份不占用保留槽
 * （保留份额留给拓扑加入型消息）。单来源洪水填
 * 不满缓存、合法新来源恒有份额。保留区未满等待
 * 终局（R18）：超份额来源的最老等待者不占空保
 * 留槽，改淘汰已满保留期的非存活身份准入（占
 * 用数不变、保留份额不减）；无可淘汰者时继续等
 * 待——拓扑至多 64 个存活身份、保留区下界 112，
 * 非存活身份的保留期时钟不被拓扑外刷新延长，
 * 身份不轮换复活刷新时钟时至多保留期量级出现
 * 可淘汰者，等待有终局而非靠缓存填满。可淘汰
 * 槽按等待队列 FIFO 分配：HELLO/HEARTBEAT
 * 新身份被拒时登记等待（靠心跳刷新、15s 过期、
 * 单来源至多 8 个），轮换新身份不得插队抢占等待
 * 中的合法新节点——错峰轮换抢占可淘汰槽的形态封
 * 死，合法等待者至多等到下一个可淘汰槽（保留期
 * 量级内）。多来源伪造源 IP 轮换/预填队列不在保
 * 护内（签名不绑源 IP，同钥不分身份，discovery.h
 * 明说）。以下 helper 调用方持 topo_mutex。 */
static void disc_pending_sweep_locked(DiscoveryManager* dm,
                                      uint64_t now) {
    for (int i = 0; i < DISC_REPLAY_PENDING_MAX; i++) {
        struct DiscPendingIdentity* q = &dm->replay_pending[i];
        if (q->used &&
            (now < q->last_attempt_ms ||
             now - q->last_attempt_ms >
                 DISC_REPLAY_PENDING_EXPIRY_MS))
            q->used = false;
    }
}

static int disc_pending_find_locked(const DiscoveryManager* dm,
                                    const char* name,
                                    uint32_t pid) {
    for (int i = 0; i < DISC_REPLAY_PENDING_MAX; i++) {
        const struct DiscPendingIdentity* q =
            &dm->replay_pending[i];
        if (q->used && q->pid == pid &&
            strcmp(q->name, name) == 0)
            return i;
    }
    return -1;
}

static int disc_pending_oldest_locked(const DiscoveryManager* dm) {
    int oldest = -1;
    for (int i = 0; i < DISC_REPLAY_PENDING_MAX; i++) {
        const struct DiscPendingIdentity* q =
            &dm->replay_pending[i];
        if (!q->used) continue;
        if (oldest < 0 ||
            q->order < dm->replay_pending[oldest].order)
            oldest = i;
    }
    return oldest;
}

/* 登记/刷新等待者。已登记则刷新尝试时刻与 seq 账；
 * 新登记受单来源上限与表容量约束，登记不上不影
 * 响拒绝结论本身。 */
static void disc_pending_record_locked(
        DiscoveryManager* dm, const NodeInfo* node,
        const DiscoveryBeaconAuth* auth, uint64_t now) {
    int idx = disc_pending_find_locked(dm, node->name, node->pid);
    if (idx >= 0) {
        struct DiscPendingIdentity* q = &dm->replay_pending[idx];
        if (auth->boot_id > q->boot_id) {
            q->boot_id = auth->boot_id;
            q->max_seq = auth->seq;
        } else if (auth->boot_id == q->boot_id &&
                   auth->seq > q->max_seq) {
            q->max_seq = auth->seq;
        }
        q->last_attempt_ms = now;
        q->attempts++;
        return;
    }
    int empty = -1, same_source = 0;
    for (int i = 0; i < DISC_REPLAY_PENDING_MAX; i++) {
        const struct DiscPendingIdentity* q =
            &dm->replay_pending[i];
        if (!q->used) {
            if (empty < 0) empty = i;
        } else if (q->src_ipv4 == node->ipv4_address) {
            same_source++;
        }
    }
    if (empty < 0 ||
        same_source >= DISC_REPLAY_PENDING_PER_SOURCE_MAX)
        return;
    struct DiscPendingIdentity* q = &dm->replay_pending[empty];
    memset(q, 0, sizeof(*q));
    q->used = true;
    snprintf(q->name, DISC_NODE_NAME_LEN, "%s", node->name);
    q->pid = node->pid;
    q->src_ipv4 = node->ipv4_address;
    q->boot_id = auth->boot_id;
    q->max_seq = auth->seq;
    q->order = ++dm->replay_pending_counter;
    q->last_attempt_ms = now;
    q->attempts = 1;
}

static int disc_source_occupancy_locked(
        const DiscoveryManager* dm, uint32_t src_ipv4) {
    int count = 0;
    for (int i = 0; i < DISC_REPLAY_MAX_IDENTITIES; i++)
        if (dm->replay_cache[i].used &&
            dm->replay_cache[i].src_ipv4 == src_ipv4)
            count++;
    return count;
}

/* 可淘汰身份单源判定（缓存满与保留区未满等待终
 * 局共用，R18）：只选非存活且保留期时钟已满
 * 120s 的最旧身份。保留期时钟只在拓扑接受时刷
 * 新，拓扑外身份持续刷新也延长不了。无可淘汰者
 * 返回 -1。调用方持 topo_mutex。 */
static int disc_replay_victim_locked(DiscoveryManager* dm,
                                     uint64_t now) {
    int victim = -1;
    for (int i = 0; i < DISC_REPLAY_MAX_IDENTITIES; i++) {
        if (!dm->replay_cache[i].used ||
            now < dm->replay_cache[i].retention_base_ms ||
            now - dm->replay_cache[i].retention_base_ms <
                DISC_REPLAY_EVICT_MIN_AGE_MS)
            continue;
        if (disc_identity_alive_locked(
                dm, dm->replay_cache[i].name,
                dm->replay_cache[i].pid))
            continue;
        if (victim < 0 ||
            dm->replay_cache[i].retention_base_ms <
                dm->replay_cache[victim].retention_base_ms)
            victim = i;
    }
    return victim;
}

/* 防重放判定（调用前已验 HMAC：验签不过的包绝不
 * 进缓存，否则攻击者用未来 seq 的伪造包毒化缓存
 * 挡住合法包）。返回 0 通过、-1 重放/陈旧/新身份
 * 无份额。topo_mutex 内判定+seq 消费原子完成，并
 * 发同包只有一个能过。
 *
 * 本函数只消费 seq（当前代 max_seq / 非当前代墓碑
 * 账），不刷新活跃/保留期时钟、不切换代际、不抬
 * max_boot_id——那些只在拓扑接受后由
 * disc_replay_apply_accepted 提交（R16）。拓扑被拒
 * 的合法包 seq 照样消耗，下一心跳 seq 更大照常通
 * 过，不留重放窗；但其时钟/代际不被污染。
 *
 * 代际判定（R15 收翻回无阻尼）：boot_id 代际有序
 * （墙钟毫秒高位 + 随机低位）。同 boot seq 必须严
 * 格递增。boot 大于已见最大代际 = 新代，通过待拓
 * 扑接受后切换。boot 小于已见最大代际 = 旧代：当
 * 前代在节点超时窗内有拓扑接受包（活跃）时一律
 * 拒绝——捕获的旧代包流 seq 逐个超过墓碑记录也
 * 翻不回拓扑，旧代 GOODBYE 杀不了当前代；当前代
 * 静默超过超时窗后才允许旧代切换（墙钟回拨/同毫
 * 秒重启后新代 boot 更小的恢复路径，此时拓扑本已
 * 判死），且已见最大代际不回退：最新代回来即翻
 * 回，旧代随即在活跃窗内再被拒，乒乓至多每静默
 * 窗一次。墓碑溢出（超 8 代）的古代 boot 同样小于
 * 已见最大代际，活跃期直接拒绝。 */
static int disc_replay_check(DiscoveryManager* dm,
                             const NodeInfo* node,
                             const DiscoveryBeaconAuth* auth,
                             uint8_t msg_type) {
    uint64_t now = disc_monotonic_ms();
    int rc = -1;
    pthread_mutex_lock(&dm->topo_mutex);
    disc_pending_sweep_locked(dm, now);
    int idx = -1, empty = -1, used = 0;
    for (int i = 0; i < DISC_REPLAY_MAX_IDENTITIES; i++) {
        if (!dm->replay_cache[i].used) {
            if (empty < 0) empty = i;
            continue;
        }
        used++;
        if (dm->replay_cache[i].pid == node->pid &&
            strcmp(dm->replay_cache[i].name, node->name) == 0)
            idx = i;
    }
    if (idx >= 0) {
        struct DiscReplayEntry* e = &dm->replay_cache[idx];
        if (auth->boot_id == e->boot_id) {
            if (auth->seq > e->max_seq) {
                e->max_seq = auth->seq;
                rc = 0;
            }
        } else {
            int tomb = disc_tombstone_index(e, auth->boot_id);
            bool seq_fresh =
                tomb < 0 ||
                auth->seq > e->tombstones[tomb].max_seq;
            bool current_silent =
                e->last_seen_ms == 0 || now < e->last_seen_ms ||
                now - e->last_seen_ms > DISC_NODE_TIMEOUT_MS;
            bool eligible =
                auth->boot_id >= e->max_boot_id || current_silent;
            if (seq_fresh) {
                /* seq 先消费：拓扑拒绝/活跃期拒绝后同包
                 * 重放必被拒绝。无墓碑古代不新建墓碑，
                 * 防捕获古代流挤掉真墓碑。 */
                disc_tombstone_consume(
                    e, auth->boot_id, auth->seq,
                    tomb >= 0 || auth->boot_id > e->max_boot_id ||
                        eligible);
                if (eligible) rc = 0;
            }
        }
        pthread_mutex_unlock(&dm->topo_mutex);
        return rc;
    }

    /* 新身份准入：先过等待队列 seq 账（等待期间同包
     * 重放不得刷新等待、不得准入），再按份额/队列
     * 判定槽位。 */
    int pend = disc_pending_find_locked(dm, node->name, node->pid);
    if (pend >= 0) {
        const struct DiscPendingIdentity* q =
            &dm->replay_pending[pend];
        if (auth->boot_id < q->boot_id ||
            (auth->boot_id == q->boot_id &&
             auth->seq <= q->max_seq)) {
            pthread_mutex_unlock(&dm->topo_mutex);
            return -1;
        }
    }
    int oldest = disc_pending_oldest_locked(dm);
    bool is_oldest_waiter = pend >= 0 && pend == oldest;
    int source_occupancy =
        disc_source_occupancy_locked(dm, node->ipv4_address);
    int slot = -1;
    if (empty >= 0) {
        /* 非保留区先到先得；保留区空槽只给公平份额
         * 内来源的 HELLO/HEARTBEAT 新身份。超份额来
         * 源即使已登记等待且排到最老、按心跳节奏重
         * 试也不得占用空保留槽（R17），单来源 HELLO
         * 洪水逐身份重试填不满缓存；QUERY/GOODBYE
         * 新身份不占用保留槽。保留区未满等待终局
         * （R18）：超份额最老等待者改淘汰已满保留期
         * 的非存活身份准入，占用数不变、空保留槽
         * 不减——等待终局不依赖缓存先被填满，无可
         * 淘汰者时继续等待（保留期时钟不被拓扑外
         * 刷新延长，见准入公平注释）。非最老等待者
         * 不得借淘汰插队，QUERY/GOODBYE 不走淘汰终
         * 局。 */
        if (used < DISC_REPLAY_MAX_IDENTITIES -
                       DISC_REPLAY_RESERVE_IDENTITIES ||
            ((msg_type == DISC_MSG_HELLO ||
              msg_type == DISC_MSG_HEARTBEAT) &&
             source_occupancy < DISC_REPLAY_FAIR_SOURCE_MAX)) {
            slot = empty;
        } else if ((msg_type == DISC_MSG_HELLO ||
                    msg_type == DISC_MSG_HEARTBEAT) &&
                   is_oldest_waiter) {
            slot = disc_replay_victim_locked(dm, now);
        }
    } else {
        /* 缓存满：可淘汰身份判定与保留区未满终局共
         * 用 disc_replay_victim_locked。槽位分配：等
         * 待队列最老者优先；无等待者时公平份额内来
         * 源或淘汰自身来源旧身份（自轮换）可准入，
         * 有等待者时轮换新身份不得插队。 */
        int victim = disc_replay_victim_locked(dm, now);
        if (victim >= 0 &&
            (is_oldest_waiter ||
             (oldest < 0 &&
              (source_occupancy <
                   DISC_REPLAY_FAIR_SOURCE_MAX ||
               dm->replay_cache[victim].src_ipv4 ==
                   node->ipv4_address))))
            slot = victim;
    }
    if (slot >= 0) {
        struct DiscReplayEntry* e = &dm->replay_cache[slot];
        memset(e, 0, sizeof(*e));
        e->used = true;
        snprintf(e->name, DISC_NODE_NAME_LEN, "%s", node->name);
        e->pid = node->pid;
        e->boot_id = auth->boot_id;
        e->max_boot_id = auth->boot_id;
        e->max_seq = auth->seq;
        /* last_seen=0：尚未被拓扑接受，不算当前代活
         * 跃；拓扑接受后 apply 才置位。保留期自准入
         * 起算，拓扑外刷新不延长。 */
        e->last_seen_ms = 0;
        e->retention_base_ms = now;
        e->src_ipv4 = node->ipv4_address;
        if (pend >= 0) dm->replay_pending[pend].used = false;
        rc = 0;
    } else if (msg_type == DISC_MSG_HELLO ||
               msg_type == DISC_MSG_HEARTBEAT) {
        /* 只拓扑加入型消息登记等待；QUERY/GOODBYE 新
         * 身份不占队列、不抢槽。 */
        disc_pending_record_locked(dm, node, auth, now);
    }
    pthread_mutex_unlock(&dm->topo_mutex);
    return rc;
}

/* 拓扑接受后提交时钟与代际（R16）：HELLO/HEARTBEAT
 * 入表更新、GOODBYE 匹配踢人后调用。代际切换与
 * max_boot_id 抬升只在此发生——未来代冲突包不切
 * 换，合法当前代不被锁死；旧代静默切换在此落账，
 * 最新代翻回同理。并发下已有更新代际先提交时，
 * 旧包的迟到 apply 不得切回（活跃窗守卫）。 */
static void disc_replay_apply_accepted(
        DiscoveryManager* dm, const NodeInfo* node,
        const DiscoveryBeaconAuth* auth) {
    uint64_t now = disc_monotonic_ms();
    pthread_mutex_lock(&dm->topo_mutex);
    for (int i = 0; i < DISC_REPLAY_MAX_IDENTITIES; i++) {
        struct DiscReplayEntry* e = &dm->replay_cache[i];
        if (!e->used || e->pid != node->pid ||
            strcmp(e->name, node->name) != 0)
            continue;
        if (auth->boot_id != e->boot_id) {
            bool current_silent =
                e->last_seen_ms == 0 || now < e->last_seen_ms ||
                now - e->last_seen_ms > DISC_NODE_TIMEOUT_MS;
            if (auth->boot_id < e->max_boot_id &&
                !current_silent) {
                pthread_mutex_unlock(&dm->topo_mutex);
                return;
            }
            disc_replay_switch(e, auth->boot_id, auth->seq);
            if (auth->boot_id > e->max_boot_id)
                e->max_boot_id = auth->boot_id;
        }
        disc_replay_touch(e, now);
        e->src_ipv4 = node->ipv4_address;
        break;
    }
    pthread_mutex_unlock(&dm->topo_mutex);
}

/* 测试钩子（discovery_internal.h，非公开 API）：把防
 * 重放缓存全部条目的两个时钟一并老化 age_ms，使
 * 120s 保留期与静默窗可确定性测试，不必真等。等待
 * 队列的尝试时刻不老化（等待者靠真实心跳刷新）。 */
void discovery_test_age_replay_cache(DiscoveryManager* dm,
                                     uint64_t age_ms) {
    if (!dm) return;
    pthread_mutex_lock(&dm->topo_mutex);
    for (int i = 0; i < DISC_REPLAY_MAX_IDENTITIES; i++) {
        if (!dm->replay_cache[i].used) continue;
        uint64_t* clocks[2] = {&dm->replay_cache[i].last_seen_ms,
                               &dm->replay_cache[i].retention_base_ms};
        for (int k = 0; k < 2; k++)
            *clocks[k] = *clocks[k] > age_ms ? *clocks[k] - age_ms : 0;
    }
    pthread_mutex_unlock(&dm->topo_mutex);
}

void discovery_handle_packet(DiscoveryManager* dm, const uint8_t* buf,
                             size_t len, const struct sockaddr_in* from) {
    if (!dm || !buf || !from) return;
    uint8_t msg_type;
    NodeInfo node;
    DiscoveryBeaconAuth auth;
    if (discovery_deserialize_beacon_ex(buf, len, &msg_type, &node,
                                        &auth) != 0) {
        atomic_fetch_add(&dm->rejected_packets, 1);
        return;
    }

    /* R13 混部即分区：配钥只收 v2 签名包，未配钥只收
     * v1。降级包（配钥节点收到 v1）与验不了的包
     * （未配钥收到 v2）一律拒绝计数，不静默兼容——
     * 全队须同升级同配钥（discovery.h 明说）。 */
    if ((dm->auth_enabled && auth.version != DISC_VERSION_SIGNED) ||
        (!dm->auth_enabled && auth.version != DISC_VERSION_UNSIGNED)) {
        atomic_fetch_add(&dm->rejected_packets, 1);
        atomic_fetch_add(&dm->auth_rejected_packets, 1);
        return;
    }
    if (dm->auth_enabled) {
        uint8_t expect[32];
        kun_net_auth_hmac_sha256_2(
            dm->auth_key, sizeof(dm->auth_key),
            (const uint8_t*)DISC_AUTH_BEACON_DOMAIN,
            sizeof(DISC_AUTH_BEACON_DOMAIN),
            buf, auth.signed_len, expect);
        if (!kun_net_auth_ct_equal(expect, auth.hmac, 32)) {
            atomic_fetch_add(&dm->rejected_packets, 1);
            atomic_fetch_add(&dm->auth_rejected_packets, 1);
            return;
        }
    }

    /* Skip our own messages（验签后跳过：伪造的同名包
     * 已在上面计数，不被 own-skip 吞掉） */
    if (strcmp(node.name, dm->my_name) == 0 && node.pid == dm->my_pid) return;

    /* Fill in source IP：以 recvaddr 为准，不信包内字段。
     * 防重放判定要用它做准入公平份额计数（R16），故
     * 在判定之前赋值。 */
    node.ipv4_address = from->sin_addr.s_addr;

    /* 防重放判定：所有消息类型同口径（HELLO 保活幽
     * 灵、GOODBYE 踢人、QUERY 反射都靠重放）。判定
     * 只消费 seq：身份冲突/拓扑满被拒的合法包 seq
     * 照样消耗，下一心跳 seq 更大照常通过，不留重
     * 放窗；时钟与代际切换只在拓扑接受后提交
     * （disc_replay_apply_accepted，R16），冲突包流
     * 续不了活跃窗、未来代冲突包锁不死当前代。 */
    if (dm->auth_enabled &&
        disc_replay_check(dm, &node, &auth, msg_type) != 0) {
        atomic_fetch_add(&dm->rejected_packets, 1);
        atomic_fetch_add(&dm->replay_rejected_packets, 1);
        return;
    }

    uint8_t reply[DISC_BEACON_MAX_SIZE];
    switch (msg_type) {
        case DISC_MSG_HELLO:
        case DISC_MSG_HEARTBEAT: {
            bool is_new = false, revived = false;
            int upd = topology_update(dm, &node, &is_new, &revived);
            if (upd == 0 && dm->auth_enabled)
                disc_replay_apply_accepted(dm, &node, &auth);
            if (upd != 0) {
                /* 拓扑已满(-1)/身份冲突劫持(-2)：不入表、不
                 * 触发 joined、不回复、不假报发现，计数（R2） */
                atomic_fetch_add(&dm->rejected_packets, 1);
                return;
            }
            if (msg_type == DISC_MSG_HELLO && (is_new || revived)) {
                /* 只在新发现时打印：重复 HELLO 不刷屏（R2） */
                printf("[discovery:%s] discovered '%s' (pid=%u, caps=0x%02x, %u topics)\n",
                       dm->my_name, node.name, node.pid,
                       node.capabilities, node.topic_count);
            }
            /* 新节点/复活才触发 joined：HEARTBEAT 补触发使错过
             * HELLO 的节点也能被上层感知（自动建连依赖此回调）。 */
            if (is_new || revived)
                disc_invoke_change_cb(dm, &node, true);

            if (msg_type == DISC_MSG_HELLO &&
                disc_reply_rate_ok(dm, node.ipv4_address, false)) {
                /* 收到新节点 HELLO 时立即回发心跳信标，使双方瞬间完成双向拓扑发现 */
                int rlen = serialize_beacon(reply, sizeof(reply),
                                            DISC_MSG_HEARTBEAT, dm);
                if (rlen > 0) {
                    sendto(dm->sock_fd, reply, (size_t)rlen, 0,
                           (const struct sockaddr*)&dm->mcast_addr,
                           sizeof(dm->mcast_addr));
                }
            }
            break;
        }
        case DISC_MSG_GOODBYE: {
            /* 踢人必须 name+pid+源 IP+unicast_port 四者与
             * 拓扑记录一致（R4 补绑端口）：旧实现只比 name，
             * 踢人。未配钥时 CRC 不是认证，同 IP 同 pid
             * 同端口的冒充仍在信任边界外；配钥时 GOODBYE
             * 另过 HMAC+防重放（见 discovery.h）。 */
            NodeInfo left;
            bool matched = false;
            pthread_mutex_lock(&dm->topo_mutex);
            for (uint32_t i = 0; i < dm->topology.node_count; i++) {
                NodeInfo* n = &dm->topology.nodes[i];
                if (strcmp(n->name, node.name) == 0 &&
                    n->pid == node.pid &&
                    n->ipv4_address == node.ipv4_address &&
                    n->unicast_port == node.unicast_port) {
                    if (n->alive) {
                        n->alive = false;
                        left = *n;
                        matched = true;
                    }
                    break;
                }
            }
            pthread_mutex_unlock(&dm->topo_mutex);
            if (matched && dm->auth_enabled)
                disc_replay_apply_accepted(dm, &node, &auth);
            if (matched) {
                printf("[discovery:%s] '%s' left gracefully\n",
                       dm->my_name, left.name);
                disc_invoke_change_cb(dm, &left, false);
            } else {
                atomic_fetch_add(&dm->rejected_packets, 1);
            }
            break;
        }
        case DISC_MSG_QUERY: {
            /* per-source 限速：QUERY 单播回大 beacon 是反射
             * 放大面，超限丢弃计数（R2） */
            if (!disc_reply_rate_ok(dm, node.ipv4_address, true))
                break;
            /* Respond with our HELLO to the unicast address */
            int rlen = serialize_beacon(reply, sizeof(reply),
                                        DISC_MSG_HELLO, dm);
            if (rlen > 0) {
                sendto(dm->sock_fd, reply, (size_t)rlen, 0,
                       (const struct sockaddr*)from, sizeof(*from));
            }
            break;
        }
    }
}

static void* recv_thread_fn(void* arg) {
    DiscoveryManager* dm = (DiscoveryManager*)arg;
    uint8_t buf[DISC_BEACON_MAX_SIZE];

    while (dm->running) {
        struct sockaddr_in from_addr;
        socklen_t from_len = sizeof(from_addr);
        ssize_t n = recvfrom(dm->sock_fd, buf, sizeof(buf), MSG_DONTWAIT,
                             (struct sockaddr*)&from_addr, &from_len);
        if (n <= 0) {
            usleep(100000); /* 100ms poll */
            continue;
        }
        discovery_handle_packet(dm, buf, (size_t)n, &from_addr);
    }
    return NULL;
}

/* 组播成员加入 + 出口网卡。这些 setsockopt 会进 rtnl，不能堵在调用线程上。 */
static void* mcast_join_fn(void* arg) {
    DiscoveryManager* dm = (DiscoveryManager*)arg;

    struct ip_mreq mreq;
    mreq.imr_multiaddr.s_addr = inet_addr(DISC_MULTICAST_GROUP);
    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    setsockopt(dm->sock_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));

    struct ip_mreq mreq_loop;
    mreq_loop.imr_multiaddr.s_addr = inet_addr(DISC_MULTICAST_GROUP);
    mreq_loop.imr_interface.s_addr = inet_addr("127.0.0.1");
    setsockopt(dm->sock_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq_loop, sizeof(mreq_loop));

    struct in_addr loop_if;
    loop_if.s_addr = inet_addr("127.0.0.1");
    if (setsockopt(dm->sock_fd, IPPROTO_IP, IP_MULTICAST_IF, &loop_if, sizeof(loop_if)) < 0) {
        loop_if.s_addr = htonl(INADDR_ANY);
        setsockopt(dm->sock_fd, IPPROTO_IP, IP_MULTICAST_IF, &loop_if, sizeof(loop_if));
    }

    uint8_t loop = 1;
    setsockopt(dm->sock_fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
    uint8_t ttl = 1;
    setsockopt(dm->sock_fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    atomic_store(&dm->mcast_done, 1);
    return NULL;
}

/* 等组播线程结束。仍卡在 rtnl 时 detach 并泄漏 dm：线程醒来还会写 mcast_done。
 * 返回 1 表示调用方不得再碰 dm。 */
static int discovery_reap_mcast(DiscoveryManager* dm) {
    if (!dm->mcast_thread_live) return 0;
    for (int i = 0; i < 20 && !atomic_load(&dm->mcast_done); i++)
        usleep(10000);
    if (atomic_load(&dm->mcast_done)) {
        pthread_join(dm->mcast_thread, NULL);
        dm->mcast_thread_live = 0;
        return 0;
    }
    pthread_detach(dm->mcast_thread);
    dm->mcast_thread_live = 0;
    fprintf(stderr,
            "[discovery:%s] multicast join still blocked; leaving manager until process exit\n",
            dm->my_name);
    return 1;
}

/* ══════════════════════════════════════════════════════════ */
/* 公开 API                                                    */
/* ══════════════════════════════════════════════════════════ */

DiscoveryManager* discovery_create(const char* node_name, uint8_t capabilities) {
    DiscoveryManager* dm = (DiscoveryManager*)calloc(1, sizeof(DiscoveryManager));
    if (!dm) return NULL;

    if (node_name) snprintf(dm->my_name, DISC_NODE_NAME_LEN, "%s", node_name);
    else snprintf(dm->my_name, DISC_NODE_NAME_LEN, "node_%d", getpid());
    dm->my_pid = (uint32_t)getpid();
    dm->my_capabilities = capabilities;
    dm->unicast_port = DISC_DEFAULT_UNICAST_PORT;

    /* R13 env-only 同钥域分离（用户拍板）：与 TCP 数据
     * 面同读 FLOW_NET_AUTH_PSK，env 在场（含空串）即
     * 按已配置校验，非法 create 失败 fail-closed，不
     * 静默退回未签名。只存域分离子钥，不存 PSK 原文。
     * 经 net_transport_set_auth_psk API 配钥的部署
     * discovery 仍未签名（env 未设时）——明说见
     * discovery.h/network_transport.h，须改走 env
     * 才能让 discovery 与数据面同口径。 */
    {
        const char* psk_env = getenv("FLOW_NET_AUTH_PSK");
        if (psk_env) {
            if (!kun_net_auth_psk_valid(psk_env, DISC_PSK_MIN_LEN,
                                        DISC_PSK_MAX_LEN)) {
                fprintf(stderr,
                        "[discovery] FLOW_NET_AUTH_PSK present but "
                        "invalid (len must be %d-%d, non-blank); "
                        "refusing to start unsigned\n",
                        DISC_PSK_MIN_LEN, DISC_PSK_MAX_LEN);
                free(dm);
                return NULL;
            }
            kun_net_auth_hmac_sha256(
                (const uint8_t*)psk_env, strlen(psk_env),
                (const uint8_t*)DISC_AUTH_KEY_DOMAIN,
                sizeof(DISC_AUTH_KEY_DOMAIN) - 1, dm->auth_key);
            if (!disc_make_boot_id(&dm->boot_id)) {
                fprintf(stderr,
                        "[discovery] no strong random source for "
                        "boot_id; refusing signed mode\n");
                free(dm);
                return NULL;
            }
            dm->auth_enabled = true;
        }
    }
    atomic_init(&dm->auth_seq, 0);

    pthread_mutex_init(&dm->topo_mutex, NULL);
    pthread_mutex_init(&dm->cb_mutex, NULL);
    pthread_mutex_init(&dm->rate_mutex, NULL);
    pthread_mutex_init(&dm->stop_mutex, NULL);
    pthread_cond_init(&dm->stop_cv, NULL);

    /* Setup UDP multicast socket */
    dm->sock_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (dm->sock_fd < 0) {
        volatile uint8_t* p = dm->auth_key;
        for (size_t i = 0; i < sizeof(dm->auth_key); i++) p[i] = 0;
        free(dm);
        return NULL;
    }

    int reuse = 1;
    setsockopt(dm->sock_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#ifdef SO_REUSEPORT
    setsockopt(dm->sock_fd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));
#endif
#if defined(_WIN32)
    u_long nb = 1;
    ioctlsocket((SOCKET)dm->sock_fd, FIONBIO, &nb);
#endif

    /* Bind to multicast port */
    memset(&dm->mcast_addr, 0, sizeof(dm->mcast_addr));
    dm->mcast_addr.sin_family      = AF_INET;
    dm->mcast_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    dm->mcast_addr.sin_port        = htons(DISC_MULTICAST_PORT);
    bind(dm->sock_fd, (struct sockaddr*)&dm->mcast_addr, sizeof(dm->mcast_addr));

    /* Set destination address for sending. Membership itself runs off-thread. */
    dm->mcast_addr.sin_addr.s_addr = inet_addr(DISC_MULTICAST_GROUP);

    atomic_init(&dm->mcast_done, 0);
    atomic_init(&dm->rejected_packets, 0);
    atomic_init(&dm->rate_limited_packets, 0);
    atomic_init(&dm->auth_rejected_packets, 0);
    atomic_init(&dm->replay_rejected_packets, 0);
    if (pthread_create(&dm->mcast_thread, NULL, mcast_join_fn, dm) == 0) {
        dm->mcast_thread_live = 1;
        for (int i = 0; i < 30 && !atomic_load(&dm->mcast_done); i++)
            usleep(10000);
        if (!atomic_load(&dm->mcast_done)) {
            fprintf(stderr,
                    "[discovery:%s] multicast join blocked (rtnl busy); continuing startup\n",
                    dm->my_name);
        }
    } else {
        mcast_join_fn(dm);
    }

    return dm;
}

void discovery_destroy(DiscoveryManager* dm) {
    if (!dm) return;

    if (discovery_reap_mcast(dm)) return;

    if (dm->running) discovery_stop(dm);

    /* Send GOODBYE */
    uint8_t buf[DISC_BEACON_MAX_SIZE];
    int len = serialize_beacon(buf, sizeof(buf), DISC_MSG_GOODBYE, dm);
    if (len > 0) {
        sendto(dm->sock_fd, buf, (size_t)len, 0,
               (const struct sockaddr*)&dm->mcast_addr, sizeof(dm->mcast_addr));
    }

    if (dm->sock_fd >= 0) close(dm->sock_fd);
    {
        volatile uint8_t* p = dm->auth_key;
        for (size_t i = 0; i < sizeof(dm->auth_key); i++) p[i] = 0;
    }
    pthread_mutex_destroy(&dm->topo_mutex);
    pthread_mutex_destroy(&dm->cb_mutex);
    pthread_mutex_destroy(&dm->rate_mutex);
    pthread_mutex_destroy(&dm->stop_mutex);
    pthread_cond_destroy(&dm->stop_cv);
    free(dm);
}

int discovery_start(DiscoveryManager* dm) {
    if (!dm || dm->running) return ERR_INVALID_PARAM;

    dm->running = true;
    pthread_create(&dm->beacon_thread, NULL, beacon_thread_fn, dm);
    pthread_create(&dm->recv_thread, NULL, recv_thread_fn, dm);

    printf("[discovery:%s] started (group=%s:%d, caps=0x%02x)\n",
           dm->my_name, DISC_MULTICAST_GROUP, DISC_MULTICAST_PORT,
           dm->my_capabilities);
    return 0;
}

int discovery_set_unicast_port(DiscoveryManager* dm, uint16_t port) {
    if (!dm) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&dm->stop_mutex);
    dm->unicast_port = port;
    pthread_mutex_unlock(&dm->stop_mutex);
    return 0;
}

void discovery_stop(DiscoveryManager* dm) {
    if (!dm || !dm->running) return;
    dm->running = false;

    /* 唤醒 beacon 线程：它可能在 pthread_cond_timedwait 中等待最长 2s，
     * 不发信号的话 stop 会被 pthread_join 卡住直到超时。
     * recv 线程用非阻塞 recvfrom + 100ms 轮询，最坏 100ms 退出，可接受。
     * Windows: MSG_DONTWAIT=0 且若 FIONBIO 未生效时 recvfrom 会永久阻塞，
     * 必须先 shutdown 套接字才能让 join 返回。 */
    pthread_mutex_lock(&dm->stop_mutex);
    pthread_cond_broadcast(&dm->stop_cv);
    pthread_mutex_unlock(&dm->stop_mutex);

    if (dm->sock_fd >= 0) {
#if defined(_WIN32)
        shutdown((SOCKET)dm->sock_fd, SD_BOTH);
#else
        shutdown(dm->sock_fd, SHUT_RDWR);
#endif
    }

    pthread_join(dm->beacon_thread, NULL);
    pthread_join(dm->recv_thread, NULL);
    printf("[discovery:%s] stopped\n", dm->my_name);
}

int discovery_advertise(DiscoveryManager* dm, const char* topic,
                        uint32_t type_id, uint8_t capabilities,
                        double freq_hz) {
    if (!dm || !topic) return ERR_INVALID_PARAM;

    pthread_mutex_lock(&dm->topo_mutex);
    /* Capacity check inside the lock, same critical section as the
     * append (⑯ R12): the check used to run unlocked, so concurrent
     * advertisers racing for the last slot could all pass it and
     * write my_topics[DISC_MAX_TOPICS_PER_NODE] out of bounds,
     * corrupting my_topic_count/topology (segfault reproduced).
     * Exactly one racer wins the last slot; the rest get an error. */
    if (dm->my_topic_count >= DISC_MAX_TOPICS_PER_NODE) {
        pthread_mutex_unlock(&dm->topo_mutex);
        return ERR_INVALID_PARAM;
    }
    TopicAdvert* ta = &dm->my_topics[dm->my_topic_count++];
    memset(ta, 0, sizeof(*ta));
    snprintf(ta->topic, DISC_TOPIC_NAME_LEN, "%s", topic);
    ta->type_id      = type_id;
    ta->capabilities = capabilities;
    ta->frequency_hz = freq_hz;
    pthread_mutex_unlock(&dm->topo_mutex);

    return 0;
}

int discovery_unadvertise(DiscoveryManager* dm, const char* topic) {
    if (!dm || !topic) return ERR_INVALID_PARAM;

    pthread_mutex_lock(&dm->topo_mutex);
    for (uint32_t i = 0; i < dm->my_topic_count; i++) {
        if (strcmp(dm->my_topics[i].topic, topic) == 0) {
            /* Shift remaining */
            if (i < dm->my_topic_count - 1) {
                memmove(&dm->my_topics[i], &dm->my_topics[i + 1],
                        (dm->my_topic_count - i - 1) * sizeof(TopicAdvert));
            }
            dm->my_topic_count--;
            break;
        }
    }
    pthread_mutex_unlock(&dm->topo_mutex);
    return 0;
}

int discovery_count_advertised(DiscoveryManager* dm, const char* topic) {
    if (!dm || !topic) return -1;
    int count = 0;
    pthread_mutex_lock(&dm->topo_mutex);
    for (uint32_t i = 0; i < dm->my_topic_count; i++)
        if (strcmp(dm->my_topics[i].topic, topic) == 0) count++;
    pthread_mutex_unlock(&dm->topo_mutex);
    return count;
}

int discovery_unadvertise_matching(DiscoveryManager* dm, const char* topic,
                                   uint32_t type_id, double frequency_hz) {
    if (!dm || !topic) return -1;
    int rc = -1;
    pthread_mutex_lock(&dm->topo_mutex);
    /* 从尾部找：本世新增条目 append 在尾部，既有同名条目在前，
     * 删最后一条匹配不误删既有声明（⑯ R11）。 */
    for (uint32_t i = dm->my_topic_count; i-- > 0;) {
        if (strcmp(dm->my_topics[i].topic, topic) == 0 &&
            dm->my_topics[i].type_id == type_id &&
            dm->my_topics[i].frequency_hz == frequency_hz) {
            if (i < dm->my_topic_count - 1) {
                memmove(&dm->my_topics[i], &dm->my_topics[i + 1],
                        (dm->my_topic_count - i - 1) * sizeof(TopicAdvert));
            }
            dm->my_topic_count--;
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&dm->topo_mutex);
    return rc;
}

const TopologyGraph* discovery_get_topology(DiscoveryManager* dm) {
    return dm ? &dm->topology : NULL;
}

int discovery_copy_topology(const DiscoveryManager* dm, TopologyGraph* out) {
    if (!dm || !out) return ERR_INVALID_PARAM;
    pthread_mutex_lock(&dm->topo_mutex);
    memcpy(out, &dm->topology, sizeof(TopologyGraph));
    pthread_mutex_unlock(&dm->topo_mutex);
    return 0;
}

void discovery_set_change_callback(DiscoveryManager* dm,
                                   TopologyChangeCallback cb, void* user_data) {
    if (!dm) return;
    /* 与 invoke 串行：注销返回后保证无回调在跑（R2） */
    pthread_mutex_lock(&dm->cb_mutex);
    dm->change_cb        = cb;
    dm->change_user_data = user_data;
    pthread_mutex_unlock(&dm->cb_mutex);
}

const char* discovery_my_name(const DiscoveryManager* dm) {
    return dm ? dm->my_name : NULL;
}

uint32_t discovery_my_pid(const DiscoveryManager* dm) {
    return dm ? dm->my_pid : 0;
}

/* ══════════════════════════════════════════════════════════ */
/* 自省 / 导出                                                */
/* ══════════════════════════════════════════════════════════ */

char* discovery_export_json(DiscoveryManager* dm) {
    if (!dm) return strdup("{}");

    pthread_mutex_lock(&dm->topo_mutex);

    cJSON* root = cJSON_CreateObject();
    if (!root) { pthread_mutex_unlock(&dm->topo_mutex); return NULL; }

    cJSON_AddStringToObject(root, "self", dm->my_name);

    cJSON* nodes = cJSON_CreateArray();
    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        NodeInfo* n = &dm->topology.nodes[i];
        cJSON* node = cJSON_CreateObject();
        cJSON_AddStringToObject(node, "name", n->name);
        cJSON_AddNumberToObject(node, "pid", (double)n->pid);
        cJSON_AddBoolToObject(node, "alive", n->alive);
        cJSON_AddNumberToObject(node, "caps", n->capabilities);

        cJSON* topics = cJSON_CreateArray();
        for (uint32_t j = 0; j < n->topic_count; j++) {
            cJSON* topic = cJSON_CreateObject();
            cJSON_AddStringToObject(topic, "topic", n->topics[j].topic);
            char type_id_str[16];
            snprintf(type_id_str, sizeof(type_id_str), "0x%08x", n->topics[j].type_id);
            cJSON_AddStringToObject(topic, "type_id", type_id_str);
            cJSON_AddNumberToObject(topic, "freq", n->topics[j].frequency_hz);
            cJSON_AddNumberToObject(topic, "caps", n->topics[j].capabilities);
            const char* role = "unknown";
            bool is_pub = (n->topics[j].capabilities & CAP_PUBLISHER) != 0;
            bool is_sub = (n->topics[j].capabilities & CAP_SUBSCRIBER) != 0;
            if (is_pub && is_sub) role = "pubsub";
            else if (is_pub) role = "pub";
            else if (is_sub) role = "sub";
            cJSON_AddStringToObject(topic, "role", role);
            cJSON_AddItemToArray(topics, topic);
        }
        cJSON_AddItemToObject(node, "topics", topics);

        cJSON_AddItemToArray(nodes, node);
    }
    cJSON_AddItemToObject(root, "nodes", nodes);

    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    pthread_mutex_unlock(&dm->topo_mutex);
    return out;
}

void discovery_print_graph(DiscoveryManager* dm) {
    if (!dm) return;

    pthread_mutex_lock(&dm->topo_mutex);
    printf("\n[拓扑: %s] %u 节点\n", dm->my_name, dm->topology.node_count);
    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        NodeInfo* n = &dm->topology.nodes[i];
        printf("  %s (pid=%u) %s", n->name, n->pid, n->alive ? "●" : "○");
        if (n->topic_count > 0) {
            printf(" topics=[");
            for (uint32_t j = 0; j < n->topic_count && j < 4; j++) {
                const char* cap_str = (n->topics[j].capabilities & CAP_PUBLISHER) ? "pub" : "sub";
                printf("%s/%s", n->topics[j].topic, cap_str);
                if (j < n->topic_count - 1 && j < 3) printf(", ");
            }
            if (n->topic_count > 4) printf(" +%u more", n->topic_count - 4);
            printf("]");
        }
        printf("\n");
    }

    /* Relations */
    bool has_rel = false;
    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        for (uint32_t j = 0; j < dm->topology.node_count; j++) {
            if (dm->topology.relation[i][j] != 0) {
                if (!has_rel) { printf("  relations:\n"); has_rel = true; }
                printf("    %s -> %s (pub/sub)\n",
                       dm->topology.nodes[i].name, dm->topology.nodes[j].name);
            }
        }
    }
    printf("\n");
    pthread_mutex_unlock(&dm->topo_mutex);
}

/* ══════════════════════════════════════════════════════════ */
/* 依赖等待 / 自动 IPC                                        */
/* ══════════════════════════════════════════════════════════ */

int discovery_wait_for_deps(DiscoveryManager* dm, const char** deps,
                            int dep_count, uint32_t timeout_ms) {
    if (!dm || !deps || dep_count <= 0) return 0;

    uint64_t deadline = clock_now_us() / 1000ULL + timeout_ms;

    while (clock_now_us() / 1000ULL < deadline) {
        int found = 0;
        pthread_mutex_lock(&dm->topo_mutex);
        for (int d = 0; d < dep_count; d++) {
            for (uint32_t i = 0; i < dm->topology.node_count; i++) {
                if (strcmp(dm->topology.nodes[i].name, deps[d]) == 0 &&
                    dm->topology.nodes[i].alive) {
                    found++;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&dm->topo_mutex);

        if (found >= dep_count) {
            printf("[discovery:%s] all %d dependencies online\n", dm->my_name, dep_count);
            return 0;
        }

        usleep(500000); /* 500ms poll */
    }

    fprintf(stderr, "[discovery:%s] timeout waiting for %d dependencies\n",
            dm->my_name, dep_count);
    return ERR_INVALID_PARAM;
}

int discovery_create_ipc_channels(DiscoveryManager* dm, uint32_t max_depth) {
    if (!dm) return ERR_INVALID_PARAM;
    int created = 0;
    /* Subscriber channels whose publisher segment is not ready yet:
     * retried after topo_mutex is released (never sleep under it). */
    char pending[64][256];
    int pending_count = 0;

    pthread_mutex_lock(&dm->topo_mutex);

    for (uint32_t i = 0; i < dm->topology.node_count; i++) {
        for (uint32_t j = 0; j < dm->topology.node_count; j++) {
            if (i == j) continue;
            if (!(dm->topology.relation[i][j] & 0x01)) continue;

            /* Node i publishes to node j — create IPC channel */
            NodeInfo* pub = &dm->topology.nodes[i];
            NodeInfo* sub = &dm->topology.nodes[j];

            /* Find the matching topic */
            for (uint32_t ai = 0; ai < pub->topic_count; ai++) {
                for (uint32_t aj = 0; aj < sub->topic_count; aj++) {
                    if (strcmp(pub->topics[ai].topic, sub->topics[aj].topic) != 0)
                        continue;

                    /* Create channel name: <topic>/<pub>_to_<sub> */
                    char ch_name[256];
                    snprintf(ch_name, sizeof(ch_name), "%s_%s_to_%s",
                             pub->topics[ai].topic, pub->name, sub->name);

                    /* Determine our role: publisher, subscriber, or both */
                    IpcRole role;
                    bool we_are_pub = (strcmp(pub->name, dm->my_name) == 0);
                    bool we_are_sub = (strcmp(sub->name, dm->my_name) == 0);

                    /* Create channel on our side only */
                    if (we_are_pub) {
                        role = IPC_ROLE_PUBLISHER;
                    } else if (we_are_sub) {
                        role = IPC_ROLE_SUBSCRIBER;
                    } else {
                        continue; /* Not our channel to create */
                    }

                    IpcChannel* ch = ipc_channel_open(ch_name, role, (uint32_t)max_depth);
                    if (ch) {
                        printf("[discovery:%s] opened IPC channel '%s' for %s (role=%s)\n",
                               dm->my_name, ch_name, pub->topics[ai].topic,
                               (role == IPC_ROLE_PUBLISHER) ? "pub" : "sub");
                        created++;
                        atomic_fetch_add(&dm->ipc_channels_created, 1);
                        ipc_channel_start(ch);
                    } else if (role == IPC_ROLE_SUBSCRIBER &&
                               pending_count < 64) {
                        snprintf(pending[pending_count], 256, "%s", ch_name);
                        pending_count++;
                    } else {
                        atomic_fetch_add(&dm->ipc_channels_degraded, 1);
                        fprintf(stderr, "[discovery:%s] IPC channel '%s' open "
                                        "failed (role=%s) — degraded\n",
                                dm->my_name, ch_name,
                                (role == IPC_ROLE_PUBLISHER) ? "pub" : "sub");
                    }
                }
            }
        }
    }

    pthread_mutex_unlock(&dm->topo_mutex);

    /* Retry subscriber opens: publisher may create its segment
     * after discovery ran. Explicit failure log if still absent —
     * never a silent missing channel. */
    for (int i = 0; i < pending_count; i++) {
        IpcChannel* ch = NULL;
        for (int attempt = 0; attempt < 20 && !ch; attempt++) {
            ch = ipc_channel_open(pending[i], IPC_ROLE_SUBSCRIBER,
                                  (uint32_t)max_depth);
            if (!ch) usleep(100000);
        }
        if (ch) {
            created++;
            atomic_fetch_add(&dm->ipc_channels_created, 1);
            ipc_channel_start(ch);
        } else {
            atomic_fetch_add(&dm->ipc_channels_degraded, 1);
            fprintf(stderr, "[discovery:%s] IPC subscriber channel '%s' "
                            "still unavailable after retry — degraded\n",
                    dm->my_name, pending[i]);
        }
    }

    printf("[discovery:%s] auto-created %d IPC channels\n", dm->my_name, created);
    return created;
}

void discovery_ipc_stats(DiscoveryManager* dm, int* created, int* degraded) {
    if (created) *created = dm ? atomic_load(&dm->ipc_channels_created) : 0;
    if (degraded) *degraded = dm ? atomic_load(&dm->ipc_channels_degraded) : 0;
}

uint64_t discovery_rejected_packets(const DiscoveryManager* dm) {
    if (!dm) return 0;
    return atomic_load(&((DiscoveryManager*)dm)->rejected_packets);
}

uint64_t discovery_rate_limited_packets(const DiscoveryManager* dm) {
    if (!dm) return 0;
    return atomic_load(&((DiscoveryManager*)dm)->rate_limited_packets);
}

uint64_t discovery_auth_rejected_packets(const DiscoveryManager* dm) {
    if (!dm) return 0;
    return atomic_load(&((DiscoveryManager*)dm)->auth_rejected_packets);
}

uint64_t discovery_replay_rejected_packets(const DiscoveryManager* dm) {
    if (!dm) return 0;
    return atomic_load(&((DiscoveryManager*)dm)->replay_rejected_packets);
}

int discovery_find_publishers(const TopologyGraph* g, const char* topic,
                              const NodeInfo** out, int max) {
    if (!g || !topic || !out || max <= 0) return 0;
    int count = 0;

    for (uint32_t i = 0; i < g->node_count && count < max; i++) {
        const NodeInfo* n = &g->nodes[i];
        if (!n->alive) continue;
        for (uint32_t j = 0; j < n->topic_count; j++) {
            if (strcmp(n->topics[j].topic, topic) == 0 &&
                (n->topics[j].capabilities & CAP_PUBLISHER)) {
                out[count++] = n;
                break;
            }
        }
    }
    return count;
}
