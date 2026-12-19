/**
 * serial_port.c — 串口抽象层实现（POSIX termios）
 *
 * 仅 Linux 实现。非 Linux 提供 stub 返回 NULL/-1（errno=ENOSYS），
 * 让驱动节点能编译。
 *
 * 失败语义（2026-12-18 ⑮解析器第二块 serial 第一刀）：
 *   - read_line 超时保留部分行：旧实现超时把已读部分行当整行
 *     返回（>0 且无 '\n'），调用方拿半句 NMEA/半个点行去解析，
 *     余下半句下一轮再报一次错——一句拆两错。现部分行留在
 *     内部 pending 缓冲，超时返回 0，下次调用续拼；
 *   - 超长行显式 -2（errno=EMSGSIZE）并丢弃到行尾重同步：
 *     旧实现 buffer 满返回截断块，与完整行不可区分，截断的
 *     NMEA 前缀/点行坐标照常进解析器；
 *   - timeout_ms 是总预算（单调时钟 deadline）：旧实现每次
 *     select 重给满额超时，涓流字节可无限延长阻塞，停机
 *     should_stop 迟迟得不到响应；
 *   - serial_read 先排空 read_line 的 pending 缓冲（旧实现
 *     read_line 预读的后续行字节对 serial_read 不可见、丢失）；
 *   - serial_write 全写循环（旧单次 write 短写直接返回，
 *     调用方不查即丢尾字节）；未知波特率显式拒绝（旧静默
 *     降级 9600，配错波特率读到乱码还以为设备坏了）。
 *
 * 失败语义续（2026-12-18 ⑮下一轮，两席 8.9/8.9 一般项）：
 *   - pending 动态扩容：旧固定 4096 是头文件契约外的隐藏
 *     行长上限（bufsize=8192 的 5000 字符行仍 -2）；现按
 *     bufsize 扩容、显式上限 SERIAL_MAX_LINE 写进头文件；
 *   - discarding 与 serial_read 混用闭环：旧超长行丢弃中
 *     改 serial_read 读走行尾后标志不清，下一条完整行被
 *     read_line 整行误丢；现 serial_read 消费掉 '\n' 即
 *     解除丢弃；
 *   - serial_read timeout_ms<=0 阻塞与 read_line 同口径
 *     写进头文件（旧只写「0 超时」，传 0 期望非阻塞会挂）；
 *     非 Linux 桩未知波特率/空路径同返 EINVAL（旧 ENOSYS）。
 *
 * 失败语义续（2026-12-18 ⑮下一轮，可靠性席 8.8 一般项）：
 *   - discarding 混用只闭环了「serial_read 恰好读走行尾」
 *     形态：分段读走行尾时 raw 已把下一行行头交出，后续
 *     read_line 把残行当整行交付（截断行冒充完整行，正是
 *     第一刀封的形态）。现行边界状态机统一：serial_read
 *     消费的字节只要不以 '\n' 结尾，当前行行头即已被 raw
 *     消费，后续 read_line 丢弃该残行到行尾重同步；以
 *     '\n' 结尾则下一行完整。被 raw 截走行头的行整行丢弃，
 *     不交付残行。
 */

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1
#include "serial_port.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __linux__
#include <termios.h>
#include <sys/select.h>
#include <sys/time.h>
#include <time.h>

#define SERIAL_PENDING_INIT 4096

struct SerialPort {
    int fd;
    /* 待拼行字节流：read 预读的后续行 + 超时保留的部分行。
     * pending[rpos..rlen) 为有效区（偏移消费，不逐字节 memmove）。
     * 容量按 read_line 的 bufsize 动态扩容（上限
     * SERIAL_MAX_LINE+1），无隐藏行长截断。 */
    char*   pending;
    size_t  pending_cap;
    size_t  rpos;
    size_t  rlen;
    /* 行重同步中：当前行不可交付（超长行，或行头已被
     * serial_read 消费），丢弃到 '\n' 为止（跨调用保持） */
    int     discarding;
};

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 波特率常量映射：未知返回 (speed_t)-1 显式拒绝，不静默降级 */
static speed_t baud_to_speed(int baud) {
    switch (baud) {
        case 9600:    return B9600;
        case 19200:   return B19200;
        case 38400:   return B38400;
        case 57600:   return B57600;
        case 115200:  return B115200;
#ifdef B230400
        case 230400:  return B230400;
#endif
#ifdef B460800
        case 460800:  return B460800;
#endif
#ifdef B921600
        case 921600:  return B921600;
#endif
        default:      return (speed_t)-1;
    }
}

/* 等待可读，deadline_ms<0 表示无限。返回 1 可读、0 超时、-1 错误。 */
static int wait_readable(SerialPort* sp, int64_t deadline_ms) {
    for (;;) {
        struct timeval tv;
        struct timeval* ptv = NULL;
        if (deadline_ms >= 0) {
            int64_t remain = deadline_ms - mono_ms();
            if (remain <= 0) return 0;
            tv.tv_sec = (time_t)(remain / 1000);
            tv.tv_usec = (suseconds_t)((remain % 1000) * 1000);
            ptv = &tv;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sp->fd, &rfds);
        int rv = select(sp->fd + 1, &rfds, NULL, NULL, ptv);
        if (rv < 0) {
            if (errno == EINTR) continue;  /* 按剩余预算重试 */
            return -1;
        }
        return rv > 0 ? 1 : 0;
    }
}

/* pending 扩容到 need（压紧后 realloc）。0 成功、-1 ENOMEM。 */
static int ensure_pending(SerialPort* sp, size_t need) {
    if (sp->pending_cap >= need) return 0;
    if (sp->rpos > 0) {
        memmove(sp->pending, sp->pending + sp->rpos, sp->rlen - sp->rpos);
        sp->rlen -= sp->rpos;
        sp->rpos = 0;
    }
    char* grown = (char*)realloc(sp->pending, need);
    if (!grown) { errno = ENOMEM; return -1; }
    sp->pending = grown;
    sp->pending_cap = need;
    return 0;
}

/* 从 fd 读入 pending（先压紧）。返回 1 读到、0 超时、-1 错误/关闭。 */
static int fill_pending(SerialPort* sp, int64_t deadline_ms) {
    if (sp->rpos > 0) {
        memmove(sp->pending, sp->pending + sp->rpos, sp->rlen - sp->rpos);
        sp->rlen -= sp->rpos;
        sp->rpos = 0;
    }
    if (sp->rlen >= sp->pending_cap) return 1;  /* 已满，调用方处理 */
    int w = wait_readable(sp, deadline_ms);
    if (w <= 0) return w;
    ssize_t n = read(sp->fd, sp->pending + sp->rlen,
                     sp->pending_cap - sp->rlen);
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN) return 0;
        return -1;
    }
    if (n == 0) { errno = EIO; return -1; }  /* 设备关闭 */
    sp->rlen += (size_t)n;
    return 1;
}

/* serial_read 消费字节后更新行边界状态：消费以 '\n' 结尾
 * 则下一行行头完整、解除重同步；否则当前行行头已被 raw
 * 消费（无论此前是否 discarding），后续 read_line 必须把
 * 该残行丢弃到行尾，不得把残行当整行交付。旧实现只在
 * discarding 且 chunk 含 '\n' 时解除，分段读走行尾
 * （如 "tai" + "l\nS"）后下一行残行 "ECOND\n" 被当整行。 */
static void note_consumed(SerialPort* sp, const void* buf, size_t n) {
    if (n == 0) return;
    sp->discarding = ((const char*)buf)[n - 1] != '\n';
}
#endif /* __linux__ */

SerialPort* serial_open(const char* dev, int baud) {
#ifdef __linux__
    if (!dev || !dev[0]) { errno = EINVAL; return NULL; }
    speed_t speed = baud_to_speed(baud);
    if (speed == (speed_t)-1) { errno = EINVAL; return NULL; }
    int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return NULL;
    if (fd >= FD_SETSIZE) {  /* select 无法表示 */
        close(fd);
        errno = EINVAL;
        return NULL;
    }

    /* 取消 O_NONBLOCK，改用 select 做超时控制 */
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return NULL;
    }

    struct termios tty;
    if (tcgetattr(fd, &tty) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return NULL;
    }

    /* 配置 raw 模式（cfmakeraw 等价） */
    cfmakeraw(&tty);
    tty.c_cc[VMIN]  = 0;   /* 非阻塞 read，由 select 控制超时 */
    tty.c_cc[VTIME] = 0;
    tty.c_cflag &= ~PARENB;   /* 无校验 */
    tty.c_cflag &= ~CSTOPB;   /* 1 停止位 */
    tty.c_cflag &= ~CSIZE;
    tty.c_cflag |= CS8;       /* 8 数据位 */
    tty.c_cflag |= CLOCAL | CREAD;  /* 启用接收，无 modem 控制 */

    if (cfsetispeed(&tty, speed) != 0 || cfsetospeed(&tty, speed) != 0 ||
        tcsetattr(fd, TCSANOW, &tty) != 0 || tcflush(fd, TCIOFLUSH) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return NULL;
    }

    SerialPort* sp = (SerialPort*)calloc(1, sizeof(SerialPort));
    if (!sp) { close(fd); errno = ENOMEM; return NULL; }
    sp->pending = (char*)malloc(SERIAL_PENDING_INIT);
    if (!sp->pending) {
        free(sp);
        close(fd);
        errno = ENOMEM;
        return NULL;
    }
    sp->pending_cap = SERIAL_PENDING_INIT;
    sp->fd = fd;
    return sp;
#else
    /* 桩与 Linux 同口径先验参数：未知波特率/空路径 EINVAL，
     * 合法参数才 ENOSYS（旧一律 ENOSYS，口径差一格） */
    if (!dev || !dev[0]) { errno = EINVAL; return NULL; }
    switch (baud) {
        case 9600: case 19200: case 38400: case 57600:
        case 115200: case 230400: case 460800: case 921600:
            break;
        default:
            errno = EINVAL;
            return NULL;
    }
    errno = ENOSYS;
    return NULL;
#endif
}

int serial_read_line(SerialPort* sp, char* buf, size_t bufsize, int timeout_ms) {
#ifdef __linux__
    if (!sp || sp->fd < 0 || !buf || bufsize < 2) { errno = EINVAL; return -1; }
    /* pending 扩容到能装下调用方期望的行（上限显式
     * SERIAL_MAX_LINE+1，超限行 -2 丢弃，见头文件契约） */
    size_t need = bufsize;
    if (need > (size_t)SERIAL_MAX_LINE + 1) need = (size_t)SERIAL_MAX_LINE + 1;
    if (need < SERIAL_PENDING_INIT) need = SERIAL_PENDING_INIT;
    if (ensure_pending(sp, need) != 0) return -1;
    int64_t deadline = timeout_ms > 0 ? mono_ms() + timeout_ms : -1;

    for (;;) {
        size_t avail = sp->rlen - sp->rpos;
        const char* base = sp->pending + sp->rpos;
        const char* nl = memchr(base, '\n', avail);

        if (sp->discarding) {
            /* 超长行重同步：丢弃到行尾后继续读下一行 */
            if (nl) {
                sp->rpos += (size_t)(nl - base) + 1;
                if (sp->rpos >= sp->rlen) { sp->rpos = 0; sp->rlen = 0; }
                sp->discarding = 0;
                continue;
            }
            sp->rpos = 0;
            sp->rlen = 0;
        } else if (nl) {
            size_t line_len = (size_t)(nl - base) + 1;  /* 含 '\n' */
            if (line_len >= bufsize || line_len > (size_t)SERIAL_MAX_LINE) {
                /* 整行放不进调用方缓冲：显式 -2 并整行丢弃重同步，
                 * 不返回截断前缀冒充完整行 */
                sp->rpos += line_len;
                if (sp->rpos >= sp->rlen) { sp->rpos = 0; sp->rlen = 0; }
                errno = EMSGSIZE;
                return -2;
            }
            memcpy(buf, base, line_len);
            buf[line_len] = '\0';
            sp->rpos += line_len;
            if (sp->rpos >= sp->rlen) { sp->rpos = 0; sp->rlen = 0; }
            return (int)line_len;
        } else if (avail >= bufsize - 1 ||
                   avail > (size_t)SERIAL_MAX_LINE) {
            /* 无换行且已超调用方容量：这一行注定放不下，
             * 立即 -2 并进入丢弃重同步，不等行尾才报错 */
            sp->discarding = 1;
            sp->rpos = 0;
            sp->rlen = 0;
            errno = EMSGSIZE;
            return -2;
        }

        int f = fill_pending(sp, deadline);
        if (f == 0) {
            /* 超时：部分行留在 pending，下次调用续拼（旧实现
             * 把部分行当整行返回，一句拆两错） */
            if (deadline >= 0 && mono_ms() >= deadline) return 0;
            continue;  /* EINTR/EAGAIN 瞬时，预算内重试 */
        }
        if (f < 0) return -1;
    }
#else
    (void)sp; (void)buf; (void)bufsize; (void)timeout_ms;
    errno = ENOSYS;
    return -1;
#endif
}

int serial_read(SerialPort* sp, void* buf, size_t bufsize, int timeout_ms) {
#ifdef __linux__
    if (!sp || sp->fd < 0 || !buf || bufsize == 0) { errno = EINVAL; return -1; }
    /* 先排空 read_line 预读的 pending，不丢字节（混用行/裸读
     * 仍不推荐：pending 里可能是半行，见头文件契约） */
    size_t avail = sp->rlen - sp->rpos;
    if (avail > 0) {
        size_t n = avail < bufsize ? avail : bufsize;
        memcpy(buf, sp->pending + sp->rpos, n);
        sp->rpos += n;
        if (sp->rpos >= sp->rlen) { sp->rpos = 0; sp->rlen = 0; }
        note_consumed(sp, buf, n);
        return (int)n;
    }
    int64_t deadline = timeout_ms > 0 ? mono_ms() + timeout_ms : -1;
    for (;;) {
        int w = wait_readable(sp, deadline);
        if (w <= 0) return w;
        ssize_t n = read(sp->fd, buf, bufsize);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                if (deadline >= 0 && mono_ms() >= deadline) return 0;
                continue;
            }
            return -1;
        }
        if (n == 0) { errno = EIO; return -1; }
        note_consumed(sp, buf, (size_t)n);
        return (int)n;
    }
#else
    (void)sp; (void)buf; (void)bufsize; (void)timeout_ms;
    errno = ENOSYS;
    return -1;
#endif
}

int serial_write(SerialPort* sp, const void* data, size_t len) {
#ifdef __linux__
    if (!sp || sp->fd < 0 || (!data && len > 0)) { errno = EINVAL; return -1; }
    /* 全写循环：短写续写、EINTR 重试；中途错误返回 -1
     * （已写字节数不冒充全写成功，errno 保留原因） */
    const uint8_t* p = (const uint8_t*)data;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(sp->fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) { errno = EIO; return -1; }
        done += (size_t)n;
    }
    return (int)done;
#else
    (void)sp; (void)data; (void)len;
    errno = ENOSYS;
    return -1;
#endif
}

void serial_flush(SerialPort* sp) {
#ifdef __linux__
    if (sp && sp->fd >= 0) {
        tcflush(sp->fd, TCIOFLUSH);
        sp->rpos = 0;
        sp->rlen = 0;
        sp->discarding = 0;
    }
#else
    (void)sp;
#endif
}

void serial_close(SerialPort* sp) {
#ifdef __linux__
    if (sp) {
        if (sp->fd >= 0) close(sp->fd);
        free(sp->pending);
        free(sp);
    }
#else
    (void)sp;
#endif
}
