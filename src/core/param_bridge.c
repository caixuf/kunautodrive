/**
 * param_bridge.c — 跨进程参数读写通道（AF_UNIX 行协议）
 *
 * 见 param_bridge.h 的架构说明。服务端跑在 flow_launcher 里，客户端是 flowctl。
 */

#include "param_bridge.h"
#include "param_registry.h"
#include "error_codes.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <poll.h>
#include <fcntl.h>
#include <time.h>
#include <math.h>
#if defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#else
#include <sys/un.h>
#endif
/* ── 服务端 ───────────────────────────────────────────────── */

struct ParamBridgeServer {
    int       fd;
#if !defined(_WIN32)
    char      path[108];      /* sockaddr_un.sun_path 容量 */
    dev_t     sock_dev;       /* bind 后 socket 文件身份，stop 时只删自己的 */
    ino_t     sock_ino;
#endif
    pthread_t thread;
    volatile int running;
    /* 并发连接（R3）：慢客户端（分包拖满 2s 分帧截止）不再队头阻塞
     * 其他 flowctl。每连接一线程、上限封顶，stop 等在途连接收尾
     * 才释放 server（防 detached 线程摸已 free 的结构体）。 */
    pthread_mutex_t conn_mutex;
    pthread_cond_t  conn_done;
    int             active_conns;
};

#define PARAM_BRIDGE_MAX_CONNS 8

#if defined(_WIN32)
static int resolve_tcp_port(void) {
    const char* env = getenv(PARAM_BRIDGE_PORT_ENV);
    if (!env || !env[0]) return PARAM_BRIDGE_DEFAULT_PORT;
    int port = atoi(env);
    return (port > 0 && port <= 65535) ? port : PARAM_BRIDGE_DEFAULT_PORT;
}
#endif

#if !defined(_WIN32)
static const char* resolve_sock_path(const char* sock_path) {
    if (sock_path && sock_path[0]) return sock_path;
    const char* env = getenv(PARAM_BRIDGE_SOCK_ENV);
    if (env && env[0]) return env;
    return PARAM_BRIDGE_DEFAULT_SOCK;
}
#endif

/* 按参数实际类型解析并原子 SET：applied 与写值同一临界区
 * （param_apply_set），回执无 TOCTOU。数值解析严格：十六进制浮点、
 * 下溢到 0（1e-999）、尾随垃圾一律拒绝；回显 %.17g 不丢精度。 */
static int apply_set(const ParamEntry* e, const char* val_str,
                     char* out, size_t out_size, bool* applied_hot) {
    ParamValue v;
    memset(&v, 0, sizeof(v));
    switch (e->type) {
        case PARAM_INT: {
            char* end = NULL;
            errno = 0;
            long long x = strtoll(val_str, &end, 10);
            if (errno == ERANGE || end == val_str || (end && *end))
                return ERR_INVALID_PARAM;
            v.int_val = (int64_t)x;
            int rc = param_apply_set(e->name, v, applied_hot);
            if (rc == ERR_OK) snprintf(out, out_size, "%lld", x);
            return rc;
        }
        case PARAM_FLOAT: {
            const char* p = val_str;
            if (*p == '+' || *p == '-') p++;
            if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
                return ERR_INVALID_PARAM;   /* 十六进制浮点不收 */
            char* end = NULL;
            errno = 0;
            double x = strtod(val_str, &end);
            if (errno == ERANGE || end == val_str || (end && *end) || !isfinite(x))
                return ERR_INVALID_PARAM;
            v.float_val = x;
            int rc = param_apply_set(e->name, v, applied_hot);
            if (rc == ERR_OK) snprintf(out, out_size, "%.17g", x);
            return rc;
        }
        case PARAM_BOOL: {
            if (!strcmp(val_str, "true") || !strcmp(val_str, "1"))       v.bool_val = true;
            else if (!strcmp(val_str, "false") || !strcmp(val_str, "0")) v.bool_val = false;
            else return ERR_INVALID_PARAM;
            int rc = param_apply_set(e->name, v, applied_hot);
            if (rc == ERR_OK) snprintf(out, out_size, "%s", v.bool_val ? "true" : "false");
            return rc;
        }
        case PARAM_STRING: {
            if (strlen(val_str) >= sizeof(v.str_val)) return ERR_INVALID_PARAM;
            snprintf(v.str_val, sizeof(v.str_val), "%s", val_str);
            int rc = param_apply_set(e->name, v, applied_hot);
            if (rc == ERR_OK) snprintf(out, out_size, "%s", val_str);
            return rc;
        }
        default:
            return ERR_INVALID_PARAM;
    }
}

static void format_value(const ParamEntry* e, char* buf, size_t n) {
    switch (e->type) {
        case PARAM_INT:    snprintf(buf, n, "%lld", (long long)e->current_value.int_val); break;
        case PARAM_FLOAT:  snprintf(buf, n, "%.17g", e->current_value.float_val);          break;
        case PARAM_BOOL:   snprintf(buf, n, "%s",   e->current_value.bool_val ? "true" : "false"); break;
        case PARAM_STRING: snprintf(buf, n, "%s",   e->current_value.str_val);            break;
        default:           snprintf(buf, n, "?");                                          break;
    }
}

static const char* type_name(ParamType t) {
    switch (t) {
        case PARAM_INT:    return "int";
        case PARAM_FLOAT:  return "float";
        case PARAM_BOOL:   return "bool";
        case PARAM_STRING: return "string";
        default:           return "unknown";
    }
}

static void write_all(int fd, const char* buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        /* MSG_NOSIGNAL：对端已关（探活连接）时不让 SIGPIPE 杀进程 */
#if defined(MSG_NOSIGNAL)
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
#else
        ssize_t n = write(fd, buf + off, len - off);
#endif
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return;   /* 客户端已断开，丢弃剩余输出即可 */
        }
        off += (size_t)n;
    }
}

static void handle_list(int cfd) {
    ParamEntry buf[PARAM_MAX_ENTRIES];
    int n = param_list_all(buf, PARAM_MAX_ENTRIES);

    char line[PARAM_BRIDGE_MAX_LINE];
    int len = snprintf(line, sizeof(line), "OK %d\n", n);
    write_all(cfd, line, (size_t)len);

    for (int i = 0; i < n; i++) {
        char val[64], lo[64], hi[64];
        format_value(&buf[i], val, sizeof(val));
        /* min/max 只对数值类型有意义，其余给 "-" 占位保持列数固定 */
        if (buf[i].type == PARAM_INT) {
            snprintf(lo, sizeof(lo), "%lld", (long long)buf[i].min_value.int_val);
            snprintf(hi, sizeof(hi), "%lld", (long long)buf[i].max_value.int_val);
        } else if (buf[i].type == PARAM_FLOAT) {
            snprintf(lo, sizeof(lo), "%.17g", buf[i].min_value.float_val);
            snprintf(hi, sizeof(hi), "%.17g", buf[i].max_value.float_val);
        } else {
            snprintf(lo, sizeof(lo), "-");
            snprintf(hi, sizeof(hi), "-");
        }
        len = snprintf(line, sizeof(line), "%s %s %s %s %s %s\n",
                       buf[i].name, type_name(buf[i].type), val, lo, hi,
                       buf[i].hot_reload ? "hot" : "restart-required");
        write_all(cfd, line, (size_t)len);
    }
}

/* 严格分词：verb/name 超长拒绝不截断（截断 name 可能命中已注册
 * 前缀）；GET/LIST 不许多余 token；SET 的 value 是行内剩余部分
 * （string 值可含空格），数值类由 apply_set 再验单 token 纯净。 */
static void handle_request(int cfd, char* req) {
    char resp[PARAM_BRIDGE_MAX_LINE];
    /* 去掉 CRLF 的 \r */
    size_t rlen = strlen(req);
    if (rlen > 0 && req[rlen - 1] == '\r') req[--rlen] = '\0';

    char* p = req;
    while (*p == ' ' || *p == '\t') p++;
    char* verb = p;
    while (*p && *p != ' ' && *p != '\t') p++;
    if (*p) *p++ = '\0';
    while (*p == ' ' || *p == '\t') p++;

    if (!strcmp(verb, "LIST")) {
        if (*p) {
            snprintf(resp, sizeof(resp), "ERR %d LIST takes no arguments\n",
                     ERR_INVALID_PARAM);
            write_all(cfd, resp, strlen(resp));
            return;
        }
        handle_list(cfd);
        return;
    }

    if (strcmp(verb, "GET") != 0 && strcmp(verb, "SET") != 0) {
        snprintf(resp, sizeof(resp),
                 "ERR %d bad request (want LIST | GET <name> | SET <name> <value>)\n",
                 ERR_INVALID_PARAM);
        write_all(cfd, resp, strlen(resp));
        return;
    }

    char* name = p;
    while (*p && *p != ' ' && *p != '\t') p++;
    char* value = NULL;
    if (*p) {
        *p++ = '\0';
        while (*p == ' ' || *p == '\t') p++;
        if (*p) value = p;
    }
    if (!name[0] || strlen(name) >= PARAM_NAME_LEN) {
        snprintf(resp, sizeof(resp), "ERR %d bad param name\n", ERR_INVALID_PARAM);
        write_all(cfd, resp, strlen(resp));
        return;
    }

    if (!strcmp(verb, "GET")) {
        if (value) {
            snprintf(resp, sizeof(resp), "ERR %d GET takes exactly one name\n",
                     ERR_INVALID_PARAM);
            write_all(cfd, resp, strlen(resp));
            return;
        }
        ParamEntry entry;
        if (param_get_entry_copy(name, &entry) != ERR_OK) {
            snprintf(resp, sizeof(resp), "ERR %d unknown param '%s'\n", ERR_NOT_FOUND, name);
        } else {
            char val[80];
            format_value(&entry, val, sizeof(val));
            snprintf(resp, sizeof(resp), "OK %s\n", val);
        }
        write_all(cfd, resp, strlen(resp));
        return;
    }

    /* SET */
    if (!value) {
        snprintf(resp, sizeof(resp), "ERR %d SET needs a value\n", ERR_INVALID_PARAM);
        write_all(cfd, resp, strlen(resp));
        return;
    }
    ParamEntry entry;
    if (param_get_entry_copy(name, &entry) != ERR_OK) {
        snprintf(resp, sizeof(resp), "ERR %d unknown param '%s'\n", ERR_NOT_FOUND, name);
        write_all(cfd, resp, strlen(resp));
        return;
    }
    /* 数值/bool 值不许含空格（多余 token）；string 值保留剩余部分 */
    if (entry.type != PARAM_STRING && (strchr(value, ' ') || strchr(value, '\t'))) {
        snprintf(resp, sizeof(resp), "ERR %d value must be a single token\n",
                 ERR_INVALID_PARAM);
        write_all(cfd, resp, strlen(resp));
        return;
    }
    char applied[80] = {0};
    bool applied_hot = false;
    int rc = apply_set(&entry, value, applied, sizeof(applied), &applied_hot);
    if (rc == ERR_OK) {
        /* applied 由 param_apply_set 在写值临界区内判定，无 TOCTOU；
         * hot=回调已发/轮询下一帧生效，非 hot=已记录不保证消费。 */
        snprintf(resp, sizeof(resp), "OK %s applied=%s\n", applied,
                 applied_hot ? "hot" : "restart-required");
    } else if (rc == ERR_INVALID_PARAM) {
        char lo[64], hi[64];
        if (entry.type == PARAM_FLOAT) {
            snprintf(lo, sizeof(lo), "%.17g", entry.min_value.float_val);
            snprintf(hi, sizeof(hi), "%.17g", entry.max_value.float_val);
        } else if (entry.type == PARAM_INT) {
            snprintf(lo, sizeof(lo), "%lld", (long long)entry.min_value.int_val);
            snprintf(hi, sizeof(hi), "%lld", (long long)entry.max_value.int_val);
        } else {
            snprintf(lo, sizeof(lo), "-"); snprintf(hi, sizeof(hi), "-");
        }
        snprintf(resp, sizeof(resp),
                 "ERR %d value '%s' rejected (range [%s, %s])\n",
                 ERR_INVALID_PARAM, value, lo, hi);
    } else {
        snprintf(resp, sizeof(resp), "ERR %d set failed\n", rc);
    }
    write_all(cfd, resp, strlen(resp));
}

static int wait_readable(int fd, int timeout_ms) {
#if defined(_WIN32)
    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET((SOCKET)fd, &read_set);
    struct timeval timeout = {
        .tv_sec = timeout_ms / 1000,
        .tv_usec = (timeout_ms % 1000) * 1000
    };
    return select(0, &read_set, NULL, NULL, &timeout);
#else
    struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
    return poll(&pfd, 1, timeout_ms);
#endif
}

/* 本机属主校验：只接受同 uid 进程调参（SO_PEERCRED，Linux）。
 * 无此机制的平台退化为 socket 文件 0600 权限防线。 */
static int peer_allowed(int cfd) {
#if defined(SO_PEERCRED) && !defined(_WIN32)
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) return 0;
    return cred.uid == getuid();
#else
    (void)cfd;
    return 1;
#endif
}

static long long mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 分帧读一行：读到换行为止（分包不应用半截值，R2 修亲跑实锤的
 * "SET x 1" + 延迟 "00\n" 被应用成 1）。总截止 2s；EOF 无换行=
 * 截断拒绝；超上限拒绝。返回 1=完整一行，0=拒绝/超时/断开。 */
static int read_request_line(int cfd, char* buf, size_t cap) {
    size_t len = 0;
    long long deadline = mono_ms() + 2000;
    while (len + 1 < cap) {
        long long remain = deadline - mono_ms();
        if (remain <= 0) return 0;
        if (wait_readable(cfd, (int)remain) <= 0) return 0;
        ssize_t n = read(cfd, buf + len, cap - 1 - len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (n == 0) return 0;   /* EOF 前无换行：截断，不处理 */
        len += (size_t)n;
        buf[len] = '\0';
        char* nl = strchr(buf, '\n');
        if (nl) {
            if (nl[1] != '\0') return 0;  /* 一行之后还有数据：协议外垃圾 */
            *nl = '\0';
            return 1;
        }
    }
    return 0;   /* 超长 */
}

typedef struct {
    ParamBridgeServer* server;
    int                cfd;
} ConnArg;

static void serve_conn(ParamBridgeServer* s, int cfd) {
    (void)s;
    /* 写超时：不读响应的客户端挂不住连接线程（LIST 大响应同理）。 */
    struct timeval snd_to = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &snd_to, sizeof(snd_to));
    char req[PARAM_BRIDGE_MAX_LINE];
    if (read_request_line(cfd, req, sizeof(req))) {
        handle_request(cfd, req);
    } else {
        char resp[128];
        int len = snprintf(resp, sizeof(resp),
                           "ERR %d bad framing (want one newline-terminated line <= %d bytes)\n",
                           ERR_INVALID_PARAM, PARAM_BRIDGE_MAX_LINE - 1);
        write_all(cfd, resp, (size_t)len);
    }
    close(cfd);
}

static void* conn_thread(void* arg) {
    ConnArg* ca = (ConnArg*)arg;
    ParamBridgeServer* s = ca->server;
    serve_conn(s, ca->cfd);
    free(ca);
    pthread_mutex_lock(&s->conn_mutex);
    if (--s->active_conns == 0) pthread_cond_broadcast(&s->conn_done);
    pthread_mutex_unlock(&s->conn_mutex);
    return NULL;
}

static void* server_loop(void* arg) {
    ParamBridgeServer* s = (ParamBridgeServer*)arg;

    while (s->running) {
        /* poll 而非裸 accept：让 running 标志能在 100ms 内被看到，
         * 否则 stop() 要等到下一个客户端连上才能退出。 */
        int pr = wait_readable(s->fd, 100);
        if (pr <= 0) continue;

        int cfd = accept(s->fd, NULL, NULL);
        if (cfd < 0) continue;
        if (!peer_allowed(cfd)) {
            fprintf(stderr, "[param_bridge] rejected peer with foreign uid\n");
            close(cfd);
            continue;
        }
        /* 并发上限：满了显式回 ERR_BUSY，不静默排队到超时。 */
        pthread_mutex_lock(&s->conn_mutex);
        int full = s->active_conns >= PARAM_BRIDGE_MAX_CONNS;
        if (!full) s->active_conns++;
        pthread_mutex_unlock(&s->conn_mutex);
        if (full) {
            char resp[96];
            int len = snprintf(resp, sizeof(resp),
                               "ERR %d param bridge busy (too many connections)\n",
                               ERR_BUSY);
            write_all(cfd, resp, (size_t)len);
            close(cfd);
            continue;
        }
        ConnArg* ca = (ConnArg*)malloc(sizeof(*ca));
        pthread_t tid;
        if (!ca || pthread_create(&tid, NULL, conn_thread,
                                  (ca->server = s, ca->cfd = cfd, ca)) != 0) {
            /* 线程起不来就地服务这一条，不丢请求不泄漏计数。 */
            free(ca);
            serve_conn(s, cfd);
            pthread_mutex_lock(&s->conn_mutex);
            if (--s->active_conns == 0) pthread_cond_broadcast(&s->conn_done);
            pthread_mutex_unlock(&s->conn_mutex);
            continue;
        }
        pthread_detach(tid);
    }
    return NULL;
}

ParamBridgeServer* param_bridge_server_start(const char* sock_path) {
#if defined(_WIN32)
    (void)sock_path;
    ParamBridgeServer* s = (ParamBridgeServer*)calloc(1, sizeof(*s));
    if (!s) return NULL;
    pthread_mutex_init(&s->conn_mutex, NULL);
    pthread_cond_init(&s->conn_done, NULL);
    s->fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s->fd < 0) { free(s); return NULL; }

    int reuse = 1;
    setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)resolve_tcp_port());
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s->fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 ||
        listen(s->fd, 16) < 0) {
        close(s->fd); free(s); return NULL;
    }

    s->running = 1;
    if (pthread_create(&s->thread, NULL, server_loop, s) != 0) {
        close(s->fd); free(s); return NULL;
    }
    return s;
#else
    const char* path = resolve_sock_path(sock_path);
    if (strlen(path) >= sizeof(((struct sockaddr_un*)0)->sun_path)) {
        fprintf(stderr, "[param_bridge] socket path too long: %s\n", path);
        return NULL;   /* 不静默截断绑到另一路径 */
    }

    ParamBridgeServer* s = (ParamBridgeServer*)calloc(1, sizeof(*s));
    if (!s) return NULL;
    pthread_mutex_init(&s->conn_mutex, NULL);
    pthread_cond_init(&s->conn_done, NULL);
    snprintf(s->path, sizeof(s->path), "%s", path);

    /* 不无条件 unlink：路径上是普通文件不删（防误删/劫持）；是活着的
     * 另一个服务端 socket 不摘（防 split-brain，第二个 launcher 明确
     * 失败）；只有连不上的陈旧 socket 才清掉重绑。probe 非阻塞+
     * 200ms 截止，反复 start 尝试拖不住已有服务端；unlink 前复核
     * 身份（dev/ino），探活期间被换入的文件不删。残余：目录可写者
     * 仍可在复核与 unlink 间竞态——socket 目录应属主私有（/tmp 下
     * 靠 0600+SO_PEERCRED 兜底），契约明说。 */
    struct stat st;
    if (lstat(s->path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            fprintf(stderr, "[param_bridge] %s exists and is not a socket, refusing to unlink\n",
                    s->path);
            free(s);
            return NULL;
        }
        int probe = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un paddr;
        memset(&paddr, 0, sizeof(paddr));
        paddr.sun_family = AF_UNIX;
        snprintf(paddr.sun_path, sizeof(paddr.sun_path), "%s", s->path);
        int live = 0;
        if (probe >= 0) {
            int flags = fcntl(probe, F_GETFL, 0);
            if (flags >= 0) fcntl(probe, F_SETFL, flags | O_NONBLOCK);
            if (connect(probe, (struct sockaddr*)&paddr, sizeof(paddr)) == 0) {
                live = 1;
            } else if (errno == EINPROGRESS) {
                struct pollfd pfd = { .fd = probe, .events = POLLOUT, .revents = 0 };
                if (poll(&pfd, 1, 200) > 0) {
                    int err = 0; socklen_t elen = sizeof(err);
                    live = getsockopt(probe, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0;
                } else {
                    live = 1;   /* 探活超时按活处理，宁可拒绝启动不劫持 */
                }
            }
            close(probe);
        }
        if (live) {
            fprintf(stderr, "[param_bridge] %s already served by a live process, refusing to hijack\n",
                    s->path);
            free(s);
            return NULL;
        }
        struct stat st2;
        if (lstat(s->path, &st2) != 0 || !S_ISSOCK(st2.st_mode) ||
            st2.st_dev != st.st_dev || st2.st_ino != st.st_ino) {
            fprintf(stderr, "[param_bridge] %s changed during probe, refusing to unlink\n",
                    s->path);
            free(s);
            return NULL;
        }
        unlink(s->path);   /* 陈旧 socket（上次崩溃残留） */
    }

    s->fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s->fd < 0) { free(s); return NULL; }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", s->path);

    /* umask 绑定：socket 文件出生即 0600，无 chmod 前权限窗口 */
    mode_t old_umask = umask(0077);
    int bind_rc = bind(s->fd, (struct sockaddr*)&addr, sizeof(addr));
    umask(old_umask);
    if (bind_rc < 0 || listen(s->fd, 16) < 0) {
        close(s->fd); unlink(s->path); free(s); return NULL;
    }
    if (chmod(s->path, 0600) != 0) {
        fprintf(stderr, "[param_bridge] chmod 0600 %s failed: %s\n",
                s->path, strerror(errno));
        close(s->fd); unlink(s->path); free(s); return NULL;
    }
    if (lstat(s->path, &st) == 0) { s->sock_dev = st.st_dev; s->sock_ino = st.st_ino; }

    s->running = 1;
    if (pthread_create(&s->thread, NULL, server_loop, s) != 0) {
        close(s->fd); unlink(s->path); free(s); return NULL;
    }
    return s;
#endif
}

void param_bridge_server_stop(ParamBridgeServer* s) {
    if (!s) return;
    s->running = 0;
    pthread_join(s->thread, NULL);
    /* 等在途连接线程收尾（各自有 2s 读写截止，上界可控）才释放。 */
    pthread_mutex_lock(&s->conn_mutex);
    while (s->active_conns > 0)
        pthread_cond_wait(&s->conn_done, &s->conn_mutex);
    pthread_mutex_unlock(&s->conn_mutex);
    pthread_mutex_destroy(&s->conn_mutex);
    pthread_cond_destroy(&s->conn_done);
    close(s->fd);
#if !defined(_WIN32)
    /* 只删自己 bind 的那个 socket 文件（身份对不上说明已被别人接管） */
    struct stat st;
    if (lstat(s->path, &st) == 0 && S_ISSOCK(st.st_mode) &&
        st.st_dev == s->sock_dev && st.st_ino == s->sock_ino)
        unlink(s->path);
#endif
    free(s);
}

/* ── 客户端 ───────────────────────────────────────────────── */

int param_bridge_client_request(const char* request, char* out, size_t out_size) {
    if (!request || !out || out_size == 0) return ERR_INVALID_PARAM;
    if (strlen(request) + 2 > PARAM_BRIDGE_MAX_LINE) {
        snprintf(out, out_size, "request too long (max %d bytes)",
                 PARAM_BRIDGE_MAX_LINE - 2);
        return ERR_INVALID_PARAM;   /* 不截断请求冒充完整发送 */
    }
    if (strchr(request, '\n') || strchr(request, '\r')) {
        snprintf(out, out_size, "request must be a single line");
        return ERR_INVALID_PARAM;
    }
    out[0] = '\0';
#if defined(_WIN32)
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return ERR_IO;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)resolve_tcp_port());
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(fd);
        snprintf(out, out_size,
                 "no running FlowEngine process at 127.0.0.1:%d (start flow_launcher first)",
                 resolve_tcp_port());
        return ERR_NOT_FOUND;
    }

    char line[PARAM_BRIDGE_MAX_LINE];
    int len = snprintf(line, sizeof(line), "%s\n", request);
    struct timeval io_to = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &io_to, sizeof(io_to));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &io_to, sizeof(io_to));
    write_all(fd, line, (size_t)len);
    size_t total = 0;
    for (;;) {
        if (total >= out_size - 1) {
            char extra;
            ssize_t n = read(fd, &extra, 1);
            if (n > 0) { close(fd); snprintf(out, out_size, "response truncated"); return ERR_OVERFLOW; }
            break;
        }
        ssize_t n = read(fd, out + total, out_size - total - 1);
        if (n < 0) { if (errno == EINTR) continue; close(fd); return ERR_IO; }
        if (n == 0) break;
        total += (size_t)n;
    }
    close(fd);
    out[total] = '\0';
    while (total > 0 && (out[total - 1] == '\n' || out[total - 1] == '\r'))
        out[--total] = '\0';
    if (!strncmp(out, "OK", 2)) {
        size_t skip = (out[2] == ' ') ? 3 : 2;
        memmove(out, out + skip, total - skip + 1);
        return ERR_OK;
    }
    if (!strncmp(out, "ERR", 3)) {
        int code = ERR_INVALID_PARAM;
        char msg[PARAM_BRIDGE_MAX_LINE] = {0};
        if (sscanf(out, "ERR %d %[^\n]", &code, msg) >= 2)
            snprintf(out, out_size, "%s", msg);
        return code;
    }
    return ERR_IO;
#else

    const char* path = resolve_sock_path(NULL);
    if (strlen(path) >= sizeof(((struct sockaddr_un*)0)->sun_path)) {
        snprintf(out, out_size, "socket path too long: %s", path);
        return ERR_INVALID_PARAM;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return ERR_IO;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(fd);
        /* 最常见的情况：launcher 没跑。区分出来，好给用户可操作的提示。 */
        snprintf(out, out_size,
                 "no running FlowEngine process at %s (start flow_launcher first)", path);
        return ERR_NOT_FOUND;
    }

    char line[PARAM_BRIDGE_MAX_LINE];
    int len = snprintf(line, sizeof(line), "%s\n", request);
    struct timeval io_to = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &io_to, sizeof(io_to));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &io_to, sizeof(io_to));
    write_all(fd, line, (size_t)len);

    /* 读到 EOF —— LIST 的响应是多行，服务端应答完就 close；
     * 缓冲满且还有数据 = ERR_OVERFLOW，不把截断响应当完整 OK。 */
    size_t total = 0;
    for (;;) {
        if (total >= out_size - 1) {
            char extra;
            ssize_t n = read(fd, &extra, 1);
            if (n > 0) { close(fd); snprintf(out, out_size, "response truncated"); return ERR_OVERFLOW; }
            break;
        }
        ssize_t n = read(fd, out + total, out_size - total - 1);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd); return ERR_IO;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
    close(fd);
    out[total] = '\0';

    /* 去掉末尾换行，调用方直接 printf 即可 */
    while (total > 0 && (out[total - 1] == '\n' || out[total - 1] == '\r'))
        out[--total] = '\0';

    if (!strncmp(out, "OK", 2)) {
        /* 剥掉 "OK " 前缀，只留内容 */
        size_t skip = (out[2] == ' ') ? 3 : 2;
        memmove(out, out + skip, total - skip + 1);
        return ERR_OK;
    }
    if (!strncmp(out, "ERR", 3)) {
        int code = ERR_INVALID_PARAM;
        char msg[PARAM_BRIDGE_MAX_LINE] = {0};
        if (sscanf(out, "ERR %d %[^\n]", &code, msg) >= 2)
            snprintf(out, out_size, "%s", msg);
        return code;
    }
    return ERR_IO;
#endif
}
