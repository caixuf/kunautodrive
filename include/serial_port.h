/**
 * serial_port.h — 串口（UART）抽象层
 *
 * 封装 POSIX termios，为 GPS/IMU/LiDAR 等串口传感器驱动提供统一接口。
 * 核心能力：打开 /dev/ttyUSB* /dev/ttyAMA* 等串口设备、配置波特率/校验、
 * 按行读取（NMEA 等行协议友好）、超时控制。
 *
 * 仅 Linux 可用（依赖 termios）。非 Linux 环境提供桩函数返回 NULL/-1，
 * 让驱动节点能编译过（运行时降级为无数据）。
 *
 * 典型用法（GPS NMEA 读取）:
 *   SerialPort* sp = serial_open("/dev/ttyUSB0", 9600);
 *   if (!sp) { ... 打开失败处理 ... }
 *   char line[256];
 *   while (running) {
 *       int n = serial_read_line(sp, line, sizeof(line), 1000);  // 1s 超时
 *       if (n > 0) {
 *           GpsData gps;
 *           nmea_parse_line(&parser, line, &gps);
 *       }
 *   }
 *   serial_close(sp);
 */

#ifndef SERIAL_PORT_H
#define SERIAL_PORT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── 串口句柄（ opaque，实现见 serial_port.c ） ── */
typedef struct SerialPort SerialPort;

/* ── 波特率枚举（覆盖常见传感器用到的） ── */
typedef enum {
    SERIAL_BAUD_9600    = 9600,
    SERIAL_BAUD_19200   = 19200,
    SERIAL_BAUD_38400   = 38400,
    SERIAL_BAUD_57600   = 57600,
    SERIAL_BAUD_115200  = 115200,
    SERIAL_BAUD_230400  = 230400,
    SERIAL_BAUD_460800  = 460800,
    SERIAL_BAUD_921600  = 921600,
} SerialBaud;

/* 单行最大字节数（含 '\n'）：read_line 交付的行长须同时
 * < bufsize 且 <= SERIAL_MAX_LINE；超限行显式 -2 丢弃重同步。
 * 内部 pending 按 bufsize 动态扩容到此上限，不再有隐藏的
 * 4096 截断（旧实现 bufsize=8192 也读不到 5000 字符行）。 */
#define SERIAL_MAX_LINE 1048576

/* ── API ─────────────────────────────────────────────────── */

/**
 * 打开串口设备并配置为 raw 模式（8N1，无流控）。
 * @param dev       设备路径，如 "/dev/ttyUSB0"、"/dev/ttyAMA0"
 * @param baud      波特率（SerialBaud 枚举；未知值显式拒绝，
 *                  不静默降级 9600）
 * @return 串口句柄，失败返回 NULL（errno 保留失败原因，
 *         未知波特率/空路径为 EINVAL）
 */
SerialPort* serial_open(const char* dev, int baud);

/**
 * 读取一行（以 '\n' 结尾）。NMEA/GPGGA 等 ASCII 行协议友好。
 * timeout_ms 是总预算（涓流字节不延长）；超时时已读部分行
 * 留在内部缓冲，下次调用续拼，不把部分行当整行返回。
 * @param sp          串口句柄
 * @param buf         输出缓冲区
 * @param bufsize     缓冲区大小（行长含 '\n' 须 < bufsize
 *                    且 <= SERIAL_MAX_LINE）
 * @param timeout_ms  总超时（毫秒），<=0 表示阻塞直到读到整行
 * @return >0 整行字节数（含 '\n'，不含末尾 '\0'）；0 超时
 *         （部分行已保留）；-2 行超长（errno=EMSGSIZE，该行
 *         已丢弃并重同步到行尾）；-1 错误/设备关闭
 */
int serial_read_line(SerialPort* sp, char* buf, size_t bufsize, int timeout_ms);

/**
 * 读取裸字节（不按行）。先排空 read_line 预读缓冲。
 * 与 read_line 混用不推荐（缓冲里可能是半行）；但状态机
 * 闭环：serial_read 消费的字节以 '\n' 结尾时下一行完整，
 * 后续 read_line 正常交付；不以 '\n' 结尾时当前行行头已
 * 被 raw 消费，后续 read_line 把该残行整行丢弃到行尾
 * 重同步，绝不把残行当整行交付（分段读走超长行行尾
 * 同样适用）。
 * @param timeout_ms  总超时（毫秒），<=0 表示阻塞直到读到
 *                    字节（与 read_line 同口径，不是非阻塞）
 * @return >0 实际读取字节数；0 超时；<0 错误
 */
int serial_read(SerialPort* sp, void* buf, size_t bufsize, int timeout_ms);

/**
 * 写入数据（全写：短写续写直到 len 字节或错误）。
 * 无 deadline：对端不读时可阻塞（仓内暂无调用方，登记）。
 * @return len 全部写入；<0 错误（不冒充部分成功）
 */
int serial_write(SerialPort* sp, const void* data, size_t len);

/**
 * 刷新串口缓冲区（丢弃未读数据）。
 */
void serial_flush(SerialPort* sp);

/**
 * 关闭串口并释放资源。传入 NULL 安全。
 */
void serial_close(SerialPort* sp);

#ifdef __cplusplus
}
#endif

#endif /* SERIAL_PORT_H */
