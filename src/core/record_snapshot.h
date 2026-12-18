/**
 * record_snapshot.h — ⑧ 记录/回放共用：strict 快照 + 64 位文件定位
 *
 * bag 与 MCAP 的 open_strict 共用同一份实现（R5 前两份逐字复制，
 * 改一处漏一处即口径分叉，R6 抽共用）。内部头文件，不进公开 API。
 *
 * 快照语义：把源文件整份拷贝到匿名临时文件，预验与交付只读
 * 快照——源文件 open 后被改写/截断不影响已交付数据，预验保证
 * 绑定到交付的同一份字节。拷贝期间源变长/变短显式失败；拷贝
 * 中途被原地改写的撕裂快照过不了 CRC 预验，fail-closed。
 *
 * 代价与量级前提（明说，不假装无上限）：strict 打开多一份文件
 * 大小的临时磁盘；tmpfile 落在系统临时目录，/tmp 为 tmpfs 时
 * 大录制快照占内存、空间不足时拷贝失败显式返回 NULL（strict
 * 不可用，不降级成未快照交付）。尺寸全程 64 位（fseeko/ftello，
 * Windows _fseeki64/_ftelli64），>2GB 录制不因 32 位 long 截断。
 * 快照 fd 设 CLOEXEC：multi 模式 fork+exec 的子进程不继承。
 */
#ifndef RECORD_SNAPSHOT_H
#define RECORD_SNAPSHOT_H

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

/* 64 位 seek：offset 为有符号 64 位（SEEK_CUR 可负）。0 成功。 */
static inline int record_fseek64(FILE* fp, int64_t offset, int whence) {
#if defined(_WIN32)
    return _fseeki64(fp, (__int64)offset, whence);
#else
    return fseeko(fp, (off_t)offset, whence);
#endif
}

/* 64 位 tell：失败返回 -1。 */
static inline int64_t record_ftell64(FILE* fp) {
#if defined(_WIN32)
    return (int64_t)_ftelli64(fp);
#else
    return (int64_t)ftello(fp);
#endif
}

/* strict 快照：成功返回定位在文件头的匿名临时文件（调用方接管
 * 所有权），失败返回 NULL（源打不开/拷贝期间尺寸变化/临时空间
 * 不足均显式失败，不返回半份快照）。 */
static inline FILE* record_snapshot_file(const char* path) {
    if (!path) return NULL;
    FILE* src = fopen(path, "rb");
    if (!src) return NULL;
    if (record_fseek64(src, 0, SEEK_END) != 0) { fclose(src); return NULL; }
    int64_t size = record_ftell64(src);
    if (size < 0 || record_fseek64(src, 0, SEEK_SET) != 0) {
        fclose(src); return NULL;
    }
    FILE* snap = tmpfile();
    if (!snap) { fclose(src); return NULL; }
#if !defined(_WIN32)
    int fd = fileno(snap);
    if (fd >= 0) {
        int flags = fcntl(fd, F_GETFD);
        if (flags >= 0) (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
#endif
    uint8_t buf[65536];
    int64_t left = size;
    while (left > 0) {
        size_t want = left > (int64_t)sizeof(buf) ? sizeof(buf)
                                                  : (size_t)left;
        size_t got = fread(buf, 1, want, src);
        if (got == 0 || fwrite(buf, 1, got, snap) != got) {
            fclose(src); fclose(snap); return NULL;
        }
        left -= (int64_t)got;
    }
    if (fgetc(src) != EOF || !feof(src)) {
        fclose(src); fclose(snap); return NULL;  /* 拷贝期间变长 */
    }
    fclose(src);
    if (fflush(snap) != 0 || record_fseek64(snap, 0, SEEK_SET) != 0) {
        fclose(snap); return NULL;
    }
    return snap;
}

#endif /* RECORD_SNAPSHOT_H */
