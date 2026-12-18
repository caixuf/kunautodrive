/**
 * test_serial_port.c — serial_port 第一刀负例（⑮解析器第二块）
 * 用 pty 对真跑：部分行超时保留续拼、超长行 -2 重同步、
 * 两行一次到达、涓流总 deadline、未知波特率拒绝、
 * serial_read 排空 pending、serial_write 全写。
 * 非 Linux 无 pty/termios，跳过（stub 语义由编译背书）。
 */
#define _XOPEN_SOURCE 600
#include "serial_port.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_passed = 0, g_failed = 0;
#define TEST(name) printf("[TEST] %s\n", name)
#define ASSERT(cond, ...) do { \
    if (!(cond)) { printf("  FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); printf("\n"); g_failed++; return; } \
} while (0)
#define PASS() do { g_passed++; printf("  PASS\n"); } while (0)

#ifdef __linux__
#include <fcntl.h>
#include <stdlib.h>

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 建 pty 对：master 写、serial_open(slave) 读 */
static int open_pty_pair(int* master_out, SerialPort** sp_out) {
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) return -1;
    if (grantpt(master) != 0 || unlockpt(master) != 0) {
        close(master);
        return -1;
    }
    const char* slave = ptsname(master);
    if (!slave) { close(master); return -1; }
    SerialPort* sp = serial_open(slave, 9600);
    if (!sp) { close(master); return -1; }
    *master_out = master;
    *sp_out = sp;
    return 0;
}

static void test_partial_line_retained(void) {
    TEST("partial line retained across timeout");
    int master; SerialPort* sp;
    ASSERT(open_pty_pair(&master, &sp) == 0, "pty open");
    char buf[64];
    /* 先发半句，超时应返回 0 且不把半句当整行交出 */
    ASSERT(write(master, "$GPRMC,123", 10) == 10, "write part");
    int n = serial_read_line(sp, buf, sizeof(buf), 100);
    ASSERT(n == 0, "partial timeout returns 0, got %d (%s)", n, buf);
    /* 补齐后半句，整句一次交付 */
    ASSERT(write(master, "519,A*00\n", 9) == 9, "write rest");
    n = serial_read_line(sp, buf, sizeof(buf), 1000);
    ASSERT(n == 19 && strcmp(buf, "$GPRMC,123519,A*00\n") == 0,
           "reassembled line, n=%d buf=%s", n, buf);
    serial_close(sp);
    close(master);
    PASS();
}

static void test_overlong_line_resync(void) {
    TEST("overlong line -2 EMSGSIZE and resync");
    int master; SerialPort* sp;
    ASSERT(open_pty_pair(&master, &sp) == 0, "pty open");
    char buf[16];
    /* 40 字符行放不进 16 缓冲：显式 -2，不交付截断前缀 */
    const char* long_line = "0123456789012345678901234567890123456789\n";
    ASSERT(write(master, long_line, strlen(long_line)) ==
           (ssize_t)strlen(long_line), "write long");
    errno = 0;
    int n = serial_read_line(sp, buf, sizeof(buf), 1000);
    ASSERT(n == -2 && errno == EMSGSIZE,
           "overlong -2/EMSGSIZE, n=%d errno=%d", n, errno);
    /* 重同步后下一行正常交付（拒绝后仍可用） */
    ASSERT(write(master, "ok\n", 3) == 3, "write ok");
    n = serial_read_line(sp, buf, sizeof(buf), 1000);
    ASSERT(n == 3 && strcmp(buf, "ok\n") == 0,
           "next line after overlong, n=%d buf=%s", n, buf);
    serial_close(sp);
    close(master);
    PASS();
}

static void test_two_lines_and_pending_drain(void) {
    TEST("two lines one write; serial_read drains pending");
    int master; SerialPort* sp;
    ASSERT(open_pty_pair(&master, &sp) == 0, "pty open");
    char buf[64];
    ASSERT(write(master, "line1\nline2\n", 12) == 12, "write two");
    int n = serial_read_line(sp, buf, sizeof(buf), 1000);
    ASSERT(n == 6 && strcmp(buf, "line1\n") == 0, "first line %s", buf);
    /* 第二行已在 pending：serial_read 应排空它而不是等新数据 */
    memset(buf, 0, sizeof(buf));
    n = serial_read(sp, buf, sizeof(buf) - 1, 100);
    ASSERT(n == 6 && strcmp(buf, "line2\n") == 0,
           "pending drained by serial_read, n=%d buf=%s", n, buf);
    serial_close(sp);
    close(master);
    PASS();
}

static void test_trickle_deadline(void) {
    TEST("trickle bytes do not extend total deadline");
    int master; SerialPort* sp;
    ASSERT(open_pty_pair(&master, &sp) == 0, "pty open");
    char buf[64];
    /* 每 60ms 滴一字节、无换行：总预算 200ms 应按时超时，
     * 旧实现每次 select 重给满额会被涓流无限延长 */
    int64_t t0 = mono_ms();
    int n = -99;
    for (int i = 0; i < 20; i++) {
        if (write(master, "x", 1) != 1) break;
        n = serial_read_line(sp, buf, sizeof(buf), 200);
        if (n == 0) break;
        usleep(60000);
    }
    int64_t elapsed = mono_ms() - t0;
    ASSERT(n == 0 && elapsed < 1500,
           "deadline honored n=%d elapsed=%lldms", n, (long long)elapsed);
    serial_close(sp);
    close(master);
    PASS();
}

static void test_open_and_write_contract(void) {
    TEST("unknown baud rejected; write-all");
    errno = 0;
    SerialPort* bad = serial_open("/dev/null", 12345);
    ASSERT(bad == NULL && errno == EINVAL,
           "unknown baud EINVAL, errno=%d", errno);
    errno = 0;
    bad = serial_open("", 9600);
    ASSERT(bad == NULL && errno == EINVAL, "empty dev EINVAL");

    int master; SerialPort* sp;
    ASSERT(open_pty_pair(&master, &sp) == 0, "pty open");
    /* serial_write 全写，master 端读回核对 */
    const char* msg = "hello-serial\n";
    int n = serial_write(sp, msg, strlen(msg));
    ASSERT(n == (int)strlen(msg), "write-all n=%d", n);
    char buf[64] = {0};
    ssize_t r = read(master, buf, sizeof(buf) - 1);
    ASSERT(r == (ssize_t)strlen(msg) && strcmp(buf, msg) == 0,
           "master readback r=%zd buf=%s", r, buf);
    ASSERT(serial_write(sp, NULL, 3) == -1, "NULL data rejected");
    ASSERT(serial_write(sp, msg, 0) == 0, "zero len ok");
    serial_close(sp);
    close(master);
    PASS();
}

static void test_large_line_and_mixed_read(void) {
    TEST("5000-char line with 8192 buf; discarding+serial_read mix");
    int master; SerialPort* sp;
    ASSERT(open_pty_pair(&master, &sp) == 0, "pty open");
    /* 旧隐藏 4096 上限：bufsize=8192 的 5000 字符行仍 -2；
     * 现 pending 动态扩容，整行交付 */
    static char big[8192];
    static char wire[5016];
    memset(wire, 'a', 5000);
    wire[5000] = '\n';
    ssize_t off = 0;
    while (off < 5001) {
        ssize_t w = write(master, wire + off, (size_t)(5001 - off));
        ASSERT(w > 0, "write big line");
        off += w;
    }
    int n = serial_read_line(sp, big, sizeof(big), 2000);
    ASSERT(n == 5001 && big[0] == 'a' && big[4999] == 'a' &&
           big[5000] == '\n',
           "5000-char line delivered, n=%d", n);

    /* discarding 混用闭环：无换行超长行进 discarding 后
     * serial_read 读走行尾，下一条完整行不得被误丢 */
    char small[16];
    const char* partial = "0123456789012345678901234567890123456789";
    ASSERT(write(master, partial, strlen(partial)) ==
           (ssize_t)strlen(partial), "write partial long");
    errno = 0;
    n = serial_read_line(sp, small, sizeof(small), 1000);
    ASSERT(n == -2 && errno == EMSGSIZE, "overlong -2, n=%d", n);
    ASSERT(write(master, "rest\n", 5) == 5, "write tail");
    char raw[64] = {0};
    int total = 0;
    for (int i = 0; i < 10 && total < 5; i++) {
        int r = serial_read(sp, raw + total, sizeof(raw) - 1 - (size_t)total,
                            200);
        if (r > 0) total += r;
        if (total > 0 && raw[total - 1] == '\n') break;
    }
    ASSERT(total == 5 && strcmp(raw, "rest\n") == 0,
           "serial_read consumed overlong tail, total=%d raw=%s", total, raw);
    ASSERT(write(master, "NEXT\n", 5) == 5, "write NEXT");
    n = serial_read_line(sp, small, sizeof(small), 1000);
    ASSERT(n == 5 && strcmp(small, "NEXT\n") == 0,
           "line after mixed read not discarded, n=%d buf=%s", n, small);
    serial_close(sp);
    close(master);
    PASS();
}

static void test_segmented_mixed_read_resync(void) {
    TEST("segmented serial_read past line tail: residual discarded");
    int master; SerialPort* sp;
    ASSERT(open_pty_pair(&master, &sp) == 0, "pty open");
    char small[16];
    /* 超长行进 discarding 后分段 raw 读走行尾并截走下一行
     * 行头（"tai" + "l\nS"）：旧实现 read_line 把残行
     * "ECOND\n" 当整行交付；现残行整行丢弃、重同步到
     * 再下一行完整交付 */
    const char* partial = "0123456789012345678901234567890123456789";
    ASSERT(write(master, partial, strlen(partial)) ==
           (ssize_t)strlen(partial), "write partial long");
    errno = 0;
    int n = serial_read_line(sp, small, sizeof(small), 1000);
    ASSERT(n == -2 && errno == EMSGSIZE, "overlong -2, n=%d", n);
    const char* wire = "tail\nSECOND\nTHIRD\n";
    ASSERT(write(master, wire, strlen(wire)) == (ssize_t)strlen(wire),
           "write tail+lines");
    char raw[8] = {0};
    n = serial_read(sp, raw, 3, 1000);
    ASSERT(n == 3 && memcmp(raw, "tai", 3) == 0,
           "raw segment 1, n=%d raw=%s", n, raw);
    memset(raw, 0, sizeof(raw));
    n = serial_read(sp, raw, 3, 1000);
    ASSERT(n == 3 && memcmp(raw, "l\nS", 3) == 0,
           "raw segment 2 eats next line head, n=%d raw=%s", n, raw);
    n = serial_read_line(sp, small, sizeof(small), 1000);
    ASSERT(n == 6 && strcmp(small, "THIRD\n") == 0,
           "residual ECOND discarded, THIRD whole, n=%d buf=%s",
           n, small);

    /* 无 discarding 前置：raw 截走行头同样丢弃残行 */
    const char* wire2 = "HELLO\nWORLD\n";
    ASSERT(write(master, wire2, strlen(wire2)) == (ssize_t)strlen(wire2),
           "write wire2");
    memset(raw, 0, sizeof(raw));
    n = serial_read(sp, raw, 3, 1000);
    ASSERT(n == 3 && memcmp(raw, "HEL", 3) == 0,
           "raw eats HEL, n=%d raw=%s", n, raw);
    n = serial_read_line(sp, small, sizeof(small), 1000);
    ASSERT(n == 6 && strcmp(small, "WORLD\n") == 0,
           "residual LO discarded, WORLD whole, n=%d buf=%s",
           n, small);
    serial_close(sp);
    close(master);
    PASS();
}
#endif /* __linux__ */

int main(void) {
    printf("=== serial_port tests ===\n");
#ifdef __linux__
    test_partial_line_retained();
    test_overlong_line_resync();
    test_two_lines_and_pending_drain();
    test_trickle_deadline();
    test_open_and_write_contract();
    test_large_line_and_mixed_read();
    test_segmented_mixed_read_resync();
#else
    printf("  SKIP (non-Linux stub)\n");
#endif
    printf("\n%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
