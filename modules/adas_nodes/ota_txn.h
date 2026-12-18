/**
 * ota_txn.h — OTA 激活事务原语（⑯ 第一刀）
 *
 * 把「校验 → 落盘 → 注册表 → 改状态」事务里可独立验证的原语抽成
 * header-only 纯函数，供 model_ota_node 与失败注入测试共用同一份实现
 * （同 safety_arbiter 抽法，测的不是副本）。
 *
 * 原语：
 *   - ota_sha256_file / ota_sha256_hex：内容哈希，promote/激活绑内容
 *   - ota_atomic_copy：O_NOFOLLOW 读源、mkstemp 随机 tmp（拒符号链接
 *     预置）、边拷边哈希、fsync(tmp)→rename→fsync(父目录)；期望哈希
 *     不符在 rename 前中止，目标文件保持原样
 *   - ota_atomic_write：同口径原子写（registry/status）
 *   - ota_path_under_root：realpath 前缀校验，任意路径加载收紧到模型根
 *   - ota_cmd_file_trusted：命令文件属主/权限校验（同 uid、非组/其他可写、
 *     非符号链接）
 *
 * 返回口径：0=成功且耐久；1=已 rename 提交但目录 fsync 失败（内容已是
 * 新的、耐久性未证，调用方不得按「未提交」回滚内存状态，⑯ R2）；
 * -1=未提交、目标保持原样。不打日志（调用方负责报错口径）。
 */
#ifndef FLOWENGINE_OTA_TXN_H
#define FLOWENGINE_OTA_TXN_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── SHA-256（自实现，零依赖） ─────────────────────────────── */

typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t  buf[64];
    size_t   buflen;
} OtaSha256;

static const uint32_t ota_sha256_k[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

#define OTA_ROTR(x,n) (((x) >> (n)) | ((x) << (32 - (n))))

static inline void ota_sha256_block(OtaSha256* c, const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) |
               ((uint32_t)p[i*4+2] << 8) | (uint32_t)p[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = OTA_ROTR(w[i-15],7) ^ OTA_ROTR(w[i-15],18) ^ (w[i-15] >> 3);
        uint32_t s1 = OTA_ROTR(w[i-2],17) ^ OTA_ROTR(w[i-2],19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=c->h[0],b=c->h[1],cc=c->h[2],d=c->h[3],
             e=c->h[4],f=c->h[5],g=c->h[6],h=c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = OTA_ROTR(e,6) ^ OTA_ROTR(e,11) ^ OTA_ROTR(e,25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + ota_sha256_k[i] + w[i];
        uint32_t S0 = OTA_ROTR(a,2) ^ OTA_ROTR(a,13) ^ OTA_ROTR(a,22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + mj;
        h=g; g=f; f=e; e=d+t1; d=cc; cc=b; b=a; a=t1+t2;
    }
    c->h[0]+=a; c->h[1]+=b; c->h[2]+=cc; c->h[3]+=d;
    c->h[4]+=e; c->h[5]+=f; c->h[6]+=g;  c->h[7]+=h;
}

static inline void ota_sha256_init(OtaSha256* c) {
    static const uint32_t h0[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    };
    memcpy(c->h, h0, sizeof(h0));
    c->len = 0;
    c->buflen = 0;
}

static inline void ota_sha256_update(OtaSha256* c, const void* data, size_t n) {
    const uint8_t* p = (const uint8_t*)data;
    c->len += n;
    while (n > 0) {
        size_t take = 64 - c->buflen;
        if (take > n) take = n;
        memcpy(c->buf + c->buflen, p, take);
        c->buflen += take;
        p += take;
        n -= take;
        if (c->buflen == 64) {
            ota_sha256_block(c, c->buf);
            c->buflen = 0;
        }
    }
}

static inline void ota_sha256_final_hex(OtaSha256* c, char out_hex[65]) {
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80;
    ota_sha256_update(c, &pad, 1);
    uint8_t zero = 0;
    while (c->buflen != 56) ota_sha256_update(c, &zero, 1);
    /* 长度字段不计入 c->len 语义：直接喂块缓冲 */
    for (int i = 7; i >= 0; i--) c->buf[c->buflen++] = (uint8_t)(bits >> (i * 8));
    ota_sha256_block(c, c->buf);
    static const char hexd[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            out_hex[i*8+j] = hexd[(c->h[i] >> (28 - j*4)) & 0xf];
    out_hex[64] = '\0';
}

/* 文件内容 SHA-256（hex 小写）。源为符号链接拒绝（O_NOFOLLOW）。 */
static inline int ota_sha256_file(const char* path, char out_hex[65]) {
    if (!path || !out_hex) return -1;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -1;
    OtaSha256 c;
    ota_sha256_init(&c);
    uint8_t buf[8192];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0)
        ota_sha256_update(&c, buf, (size_t)n);
    int saved = errno;
    close(fd);
    if (n < 0) { errno = saved; return -1; }
    ota_sha256_final_hex(&c, out_hex);
    return 0;
}

/* ── 原子落盘 ──────────────────────────────────────────────── */

static inline int ota__fsync_parent_dir(const char* path) {
    char dir[PATH_MAX];
    const char* slash = strrchr(path, '/');
    if (!slash) {
        snprintf(dir, sizeof(dir), ".");
    } else if (slash == path) {
        snprintf(dir, sizeof(dir), "/");
    } else {
        size_t len = (size_t)(slash - path);
        if (len >= sizeof(dir)) return -1;
        memcpy(dir, path, len);
        dir[len] = '\0';
    }
    int dfd = open(dir, O_RDONLY);
    if (dfd < 0) return -1;
    int rc = fsync(dfd);
    int saved = errno;
    close(dfd);
    errno = saved;
    return rc;
}

/* 在 dst 同目录建随机 tmp（mkstemp，O_EXCL 语义，预置符号链接跟不进来）。
 * 成功返回 fd 并把 tmp 路径写入 tmp_out。 */
static inline int ota__open_tmp_sibling(const char* dst, char* tmp_out, size_t tmp_cap) {
    if (snprintf(tmp_out, tmp_cap, "%s.tmpXXXXXX", dst) >= (int)tmp_cap) return -1;
    int fd = mkstemp(tmp_out);
    if (fd < 0) return -1;
    /* mkstemp 默认 0600；模型/注册表需同机其他进程可读，显式 0644 */
    if (fchmod(fd, 0644) != 0) {
        int saved = errno;
        close(fd);
        unlink(tmp_out);
        errno = saved;
        return -1;
    }
    return fd;
}

static inline int ota__write_all(int fd, const void* data, size_t n) {
    const uint8_t* p = (const uint8_t*)data;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += (size_t)w;
        n -= (size_t)w;
    }
    return 0;
}

/* 原子写：tmp→fsync→rename→fsync(目录)。任一步失败目标保持原样。 */
static inline int ota_atomic_write(const char* dst, const void* data, size_t n) {
    if (!dst || (!data && n > 0)) return -1;
    char tmp[PATH_MAX];
    int fd = ota__open_tmp_sibling(dst, tmp, sizeof(tmp));
    if (fd < 0) return -1;
    int rc = -1;
    if (ota__write_all(fd, data, n) != 0) goto out;
    if (fsync(fd) != 0) goto out;
    if (close(fd) != 0) { fd = -1; goto out; }
    fd = -1;
    if (rename(tmp, dst) != 0) goto out;
    if (ota__fsync_parent_dir(dst) != 0) return 1;  /* 已提交，耐久性未证 */
    return 0;
out:;
    int saved = errno;
    if (fd >= 0) close(fd);
    unlink(tmp);
    errno = saved;
    return rc;
}

/**
 * 原子复制 src→dst，边拷边算 SHA-256。
 * expected_sha256_hex 非空时，内容哈希不符在 rename 前中止（评估后换
 * 文件、复制中被改都进不了 runtime）。actual_hex_out 非空时回填实测哈希。
 * src 符号链接拒绝；dst 预置符号链接不跟随（rename 替换链接本身）。
 */
static inline int ota_atomic_copy(const char* src, const char* dst,
                                  const char* expected_sha256_hex,
                                  char actual_hex_out[65]) {
    if (!src || !dst) return -1;
    int fi = open(src, O_RDONLY | O_NOFOLLOW);
    if (fi < 0) return -1;
    struct stat st;
    if (fstat(fi, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fi);
        errno = EINVAL;
        return -1;
    }
    char tmp[PATH_MAX];
    int fo = ota__open_tmp_sibling(dst, tmp, sizeof(tmp));
    if (fo < 0) {
        int saved = errno;
        close(fi);
        errno = saved;
        return -1;
    }
    OtaSha256 c;
    ota_sha256_init(&c);
    uint8_t buf[8192];
    ssize_t n;
    int rc = -1;
    while ((n = read(fi, buf, sizeof(buf))) > 0) {
        ota_sha256_update(&c, buf, (size_t)n);
        if (ota__write_all(fo, buf, (size_t)n) != 0) goto out;
    }
    if (n < 0) goto out;
    {
        char actual[65];
        ota_sha256_final_hex(&c, actual);
        if (actual_hex_out) memcpy(actual_hex_out, actual, 65);
        if (expected_sha256_hex && expected_sha256_hex[0] &&
            strcmp(actual, expected_sha256_hex) != 0) {
            errno = EINVAL;  /* 内容与评估/命令绑定哈希不符 */
            goto out;
        }
    }
    if (fsync(fo) != 0) goto out;
    if (close(fo) != 0) { fo = -1; goto out; }
    fo = -1;
    if (rename(tmp, dst) != 0) goto out;
    close(fi);
    if (ota__fsync_parent_dir(dst) != 0) return 1;  /* 已提交，耐久性未证 */
    return 0;
out:;
    int saved = errno;
    if (fo >= 0) close(fo);
    close(fi);
    unlink(tmp);
    errno = saved;
    return rc;
}

/* ── 路径与命令文件信任校验 ────────────────────────────────── */

/* path（须存在）realpath 后是否位于 root（须存在）之内（含 root 本身）。
 * 符号链接逃逸在此被 realpath 摊平后拒绝。 */
/* 内容寻址存储目录 <root>/.ota_store 的安全准备：预置符号链接指向
 * 根外时拒绝（旧 mkdir EEXIST 即接受，store 文件会落到根外，⑯ R2）。
 * 成功把目录路径写入 dir_out 返回 0。 */
static inline int ota_store_dir_prepare(const char* root, char* dir_out,
                                        size_t cap) {
    if (!root || !root[0] || !dir_out) return -1;
    if (snprintf(dir_out, cap, "%s/.ota_store", root) >= (int)cap) return -1;
    struct stat st;
    if (lstat(dir_out, &st) == 0) {
        if (!S_ISDIR(st.st_mode)) return -1;  /* 符号链接/普通文件全拒 */
    } else {
        if (mkdir(dir_out, 0755) != 0 && errno != EEXIST) return -1;
        if (lstat(dir_out, &st) != 0 || !S_ISDIR(st.st_mode)) return -1;
    }
    /* realpath 必须恰为 <root_real>/.ota_store，防中间层链接逃逸 */
    char rr[PATH_MAX], rd[PATH_MAX], expect[PATH_MAX];
    if (!realpath(root, rr) || !realpath(dir_out, rd)) return -1;
    if (snprintf(expect, sizeof(expect), "%s/.ota_store", rr) >= (int)sizeof(expect))
        return -1;
    return strcmp(rd, expect) == 0 ? 0 : -1;
}

static inline int ota_path_under_root(const char* path, const char* root) {
    if (!path || !root || !path[0] || !root[0]) return 0;
    char rp[PATH_MAX], rr[PATH_MAX];
    if (!realpath(path, rp)) return 0;
    if (!realpath(root, rr)) return 0;
    size_t rl = strlen(rr);
    if (strncmp(rp, rr, rl) != 0) return 0;
    return rp[rl] == '\0' || rp[rl] == '/' || rl == 1;  /* rl==1: root="/" */
}

/**
 * 命令文件可信判定：普通文件、非符号链接、属主为本进程 uid、
 * 组/其他人不可写。/tmp 下预置他人命令文件/符号链接在此被拒。
 * 返回 1 可信，0 不可信/不存在；st_out 非空时回填 lstat。
 */
static inline int ota_cmd_file_trusted(const char* path, struct stat* st_out) {
    if (!path) return 0;
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (st_out) *st_out = st;
    if (!S_ISREG(st.st_mode)) return 0;          /* 符号链接/目录/FIFO 全拒 */
    if (st.st_uid != getuid()) return 0;
    if (st.st_mode & (S_IWGRP | S_IWOTH)) return 0;
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* FLOWENGINE_OTA_TXN_H */
