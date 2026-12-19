#ifndef KUN_NET_AUTH_C_H
#define KUN_NET_AUTH_C_H

/**
 * net_auth_c.h — 跨机认证密码学原语的 C 单源（④ R13）。
 *
 * TCP 数据面（C++，src/cpp/net_auth.h 薄 wrapper）与
 * discovery beacon 签名（C，src/core/discovery.c）共用
 * 这一份 SHA-256/HMAC-SHA256/定长比较/PSK 合法性判定，
 * 不再各写一份。仓内无 OpenSSL/mbedtls 依赖，为避免给
 * 构建契约新增系统库依赖，这里放自包含实现，由
 * tests/test_network_transport.cpp 以 FIPS 180-4 /
 * RFC 4231 标准向量背书（不是自产自验）。
 *
 * 能力边界（明说）：HMAC 只证明持钥，不加密、不做逐帧
 * 完整性，无信道绑定（中继转发不在保护内），同钥节点
 * 不区分身份，弱 PSK 可被收割证明后离线爆破。
 */

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KUN_NET_AUTH_PSK_MIN_LEN 16
#define KUN_NET_AUTH_PSK_MAX_LEN 128

/* PSK 合法性单源（env/API/discovery 共用）：长度在
 * [min_len,max_len] 且非纯空白——空串（env 在场但未
 * 注入）与纯空白占位一律拒绝，不静默退回明文。
 * 长度门不保证熵：部署须用高熵随机串。 */
static inline bool kun_net_auth_psk_valid(const char* psk,
                                          size_t min_len,
                                          size_t max_len) {
    if (!psk) return false;
    size_t len = strlen(psk);
    if (len < min_len || len > max_len) return false;
    for (size_t i = 0; i < len; i++) {
        char c = psk[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n' &&
            c != '\v' && c != '\f')
            return true;
    }
    return false;  /* 纯空白占位 */
}

typedef struct {
    uint8_t  block[64];
    uint32_t datalen;
    uint64_t bitlen;
    uint32_t state[8];
} kun_net_auth_sha256_ctx;

static inline uint32_t kun_net_auth_rotr_(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32 - n));
}

static inline void kun_net_auth_sha256_transform_(
        kun_net_auth_sha256_ctx* ctx) {
    static const uint32_t k[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,
        0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,
        0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,
        0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,
        0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,
        0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,
        0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,
        0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,
        0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u};
    uint32_t m[64];
    for (int i = 0, j = 0; i < 16; ++i, j += 4) {
        m[i] = ((uint32_t)ctx->block[j] << 24) |
               ((uint32_t)ctx->block[j + 1] << 16) |
               ((uint32_t)ctx->block[j + 2] << 8) |
               (uint32_t)ctx->block[j + 3];
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = kun_net_auth_rotr_(m[i - 15], 7) ^
                      kun_net_auth_rotr_(m[i - 15], 18) ^
                      (m[i - 15] >> 3);
        uint32_t s1 = kun_net_auth_rotr_(m[i - 2], 17) ^
                      kun_net_auth_rotr_(m[i - 2], 19) ^
                      (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1],
             c = ctx->state[2], d = ctx->state[3],
             e = ctx->state[4], f = ctx->state[5],
             g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t s1 = kun_net_auth_rotr_(e, 6) ^
                      kun_net_auth_rotr_(e, 11) ^
                      kun_net_auth_rotr_(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + k[i] + m[i];
        uint32_t s0 = kun_net_auth_rotr_(a, 2) ^
                      kun_net_auth_rotr_(a, 13) ^
                      kun_net_auth_rotr_(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b;
    ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f;
    ctx->state[6] += g; ctx->state[7] += h;
}

static inline void kun_net_auth_sha256_init(
        kun_net_auth_sha256_ctx* ctx) {
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->bitlen = 0;
    ctx->datalen = 0;
}

static inline void kun_net_auth_sha256_update(
        kun_net_auth_sha256_ctx* ctx, const uint8_t* data,
        size_t len) {
    for (size_t i = 0; i < len; ++i) {
        ctx->block[ctx->datalen] = data[i];
        ctx->datalen++;
        if (ctx->datalen == 64) {
            kun_net_auth_sha256_transform_(ctx);
            ctx->bitlen += 512;
            ctx->datalen = 0;
        }
    }
}

static inline void kun_net_auth_sha256_final(
        kun_net_auth_sha256_ctx* ctx, uint8_t hash[32]) {
    uint32_t i = ctx->datalen;
    if (ctx->datalen < 56) {
        ctx->block[i++] = 0x80;
        while (i < 56) ctx->block[i++] = 0x00;
    } else {
        ctx->block[i++] = 0x80;
        while (i < 64) ctx->block[i++] = 0x00;
        kun_net_auth_sha256_transform_(ctx);
        memset(ctx->block, 0, 56);
    }
    ctx->bitlen += (uint64_t)ctx->datalen * 8u;
    ctx->block[63] = (uint8_t)ctx->bitlen;
    ctx->block[62] = (uint8_t)(ctx->bitlen >> 8);
    ctx->block[61] = (uint8_t)(ctx->bitlen >> 16);
    ctx->block[60] = (uint8_t)(ctx->bitlen >> 24);
    ctx->block[59] = (uint8_t)(ctx->bitlen >> 32);
    ctx->block[58] = (uint8_t)(ctx->bitlen >> 40);
    ctx->block[57] = (uint8_t)(ctx->bitlen >> 48);
    ctx->block[56] = (uint8_t)(ctx->bitlen >> 56);
    kun_net_auth_sha256_transform_(ctx);
    for (int j = 0; j < 8; ++j) {
        for (int k = 0; k < 4; ++k) {
            hash[j * 4 + k] =
                (uint8_t)((ctx->state[j] >> (24 - k * 8)) & 0xffu);
        }
    }
}

static inline void kun_net_auth_sha256(const uint8_t* data,
                                       size_t len,
                                       uint8_t out[32]) {
    kun_net_auth_sha256_ctx ctx;
    kun_net_auth_sha256_init(&ctx);
    kun_net_auth_sha256_update(&ctx, data, len);
    kun_net_auth_sha256_final(&ctx, out);
}

/* HMAC-SHA256（RFC 2104），消息可分两段（域分离串 +
 * 正文），任一段可为 NULL/0。key 超块长先哈希，短补零。 */
static inline void kun_net_auth_hmac_sha256_2(
        const uint8_t* key, size_t key_len,
        const uint8_t* msg1, size_t msg1_len,
        const uint8_t* msg2, size_t msg2_len,
        uint8_t out[32]) {
    uint8_t key_block[64] = {0};
    if (key_len > 64) {
        kun_net_auth_sha256(key, key_len, key_block);
    } else if (key_len > 0) {
        memcpy(key_block, key, key_len);
    }
    uint8_t pad[64];
    uint8_t inner_hash[32];
    kun_net_auth_sha256_ctx ctx;
    for (int i = 0; i < 64; ++i)
        pad[i] = (uint8_t)(key_block[i] ^ 0x36);
    kun_net_auth_sha256_init(&ctx);
    kun_net_auth_sha256_update(&ctx, pad, 64);
    if (msg1_len > 0) kun_net_auth_sha256_update(&ctx, msg1, msg1_len);
    if (msg2_len > 0) kun_net_auth_sha256_update(&ctx, msg2, msg2_len);
    kun_net_auth_sha256_final(&ctx, inner_hash);
    for (int i = 0; i < 64; ++i)
        pad[i] = (uint8_t)(key_block[i] ^ 0x5c);
    kun_net_auth_sha256_init(&ctx);
    kun_net_auth_sha256_update(&ctx, pad, 64);
    kun_net_auth_sha256_update(&ctx, inner_hash, 32);
    kun_net_auth_sha256_final(&ctx, out);
    /* 尽力清掉 key 材料副本（编译器仍可能保留，属纵深）。 */
    volatile uint8_t* p = key_block;
    for (int i = 0; i < 64; ++i) p[i] = 0;
    p = pad;
    for (int i = 0; i < 64; ++i) p[i] = 0;
}

static inline void kun_net_auth_hmac_sha256(
        const uint8_t* key, size_t key_len,
        const uint8_t* msg, size_t msg_len, uint8_t out[32]) {
    kun_net_auth_hmac_sha256_2(key, key_len, msg, msg_len,
                               NULL, 0, out);
}

/* 定长比较：不因首个不同字节提前返回。 */
static inline bool kun_net_auth_ct_equal(const uint8_t* a,
                                         const uint8_t* b,
                                         size_t len) {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i)
        diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}

#ifdef __cplusplus
}
#endif

#endif /* KUN_NET_AUTH_C_H */
