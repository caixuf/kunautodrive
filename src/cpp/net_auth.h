/**
 * net_auth.h — TCP 数据面 PSK 挑战-应答的密码学原语（④ R7）。
 *
 * 仓内无 OpenSSL/mbedtls 依赖，为避免给构建契约新增系统库
 * 依赖，这里放一份自包含 SHA-256 + HMAC-SHA256 实现，
 * 由 tests/test_network_transport.cpp 以 FIPS 180-4 /
 * RFC 4231 标准向量背书（不是自产自验）。
 *
 * 能力边界（明说）：HMAC 挑战-应答只证明对端在建连时刻
 * 持有同一 PSK，防不知钥者在线冒充/未认证注入；不加密、
 * 不做逐帧完整性，无信道绑定（中继转发握手不在保护内），
 * 握手后链路被劫持/窃听不在保护内，discovery 信标仍未
 * 认证，弱 PSK 可被收割证明后离线爆破。TLS/逐帧 AEAD、
 * discovery 签名登记后续（见 network_transport.h）。
 */
#ifndef KUN_NET_AUTH_H
#define KUN_NET_AUTH_H

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace kun_net_auth {

class Sha256 {
  public:
    Sha256() { reset(); }

    void reset() {
        state_[0] = 0x6a09e667u; state_[1] = 0xbb67ae85u;
        state_[2] = 0x3c6ef372u; state_[3] = 0xa54ff53au;
        state_[4] = 0x510e527fu; state_[5] = 0x9b05688cu;
        state_[6] = 0x1f83d9abu; state_[7] = 0x5be0cd19u;
        bitlen_ = 0;
        datalen_ = 0;
    }

    void update(const uint8_t* data, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            block_[datalen_] = data[i];
            datalen_++;
            if (datalen_ == 64) {
                transform();
                bitlen_ += 512;
                datalen_ = 0;
            }
        }
    }

    void final(uint8_t hash[32]) {
        uint32_t i = datalen_;
        if (datalen_ < 56) {
            block_[i++] = 0x80;
            while (i < 56) block_[i++] = 0x00;
        } else {
            block_[i++] = 0x80;
            while (i < 64) block_[i++] = 0x00;
            transform();
            std::memset(block_, 0, 56);
        }
        bitlen_ += (uint64_t)datalen_ * 8u;
        block_[63] = (uint8_t)bitlen_;
        block_[62] = (uint8_t)(bitlen_ >> 8);
        block_[61] = (uint8_t)(bitlen_ >> 16);
        block_[60] = (uint8_t)(bitlen_ >> 24);
        block_[59] = (uint8_t)(bitlen_ >> 32);
        block_[58] = (uint8_t)(bitlen_ >> 40);
        block_[57] = (uint8_t)(bitlen_ >> 48);
        block_[56] = (uint8_t)(bitlen_ >> 56);
        transform();
        for (int j = 0; j < 8; ++j) {
            for (int k = 0; k < 4; ++k) {
                hash[j * 4 + k] =
                    (uint8_t)((state_[j] >> (24 - k * 8)) & 0xffu);
            }
        }
    }

  private:
    static uint32_t rotr(uint32_t x, uint32_t n) {
        return (x >> n) | (x << (32 - n));
    }

    void transform() {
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
            m[i] = ((uint32_t)block_[j] << 24) |
                   ((uint32_t)block_[j + 1] << 16) |
                   ((uint32_t)block_[j + 2] << 8) |
                   (uint32_t)block_[j + 3];
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(m[i - 15], 7) ^ rotr(m[i - 15], 18) ^
                          (m[i - 15] >> 3);
            uint32_t s1 = rotr(m[i - 2], 17) ^ rotr(m[i - 2], 19) ^
                          (m[i - 2] >> 10);
            m[i] = m[i - 16] + s0 + m[i - 7] + s1;
        }
        uint32_t a = state_[0], b = state_[1], c = state_[2],
                 d = state_[3], e = state_[4], f = state_[5],
                 g = state_[6], h = state_[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = h + s1 + ch + k[i] + m[i];
            uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = s0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        state_[0] += a; state_[1] += b; state_[2] += c;
        state_[3] += d; state_[4] += e; state_[5] += f;
        state_[6] += g; state_[7] += h;
    }

    uint8_t  block_[64] = {};
    uint32_t datalen_ = 0;
    uint64_t bitlen_ = 0;
    uint32_t state_[8] = {};
};

inline void sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
    Sha256 h;
    h.update(data, len);
    h.final(out);
}

/* HMAC-SHA256（RFC 2104）：key 超块长先哈希，短 key 补零。 */
inline void hmac_sha256(const uint8_t* key, size_t key_len,
                        const uint8_t* msg, size_t msg_len,
                        uint8_t out[32]) {
    uint8_t key_block[64] = {};
    if (key_len > 64) {
        sha256(key, key_len, key_block);
    } else if (key_len > 0) {
        std::memcpy(key_block, key, key_len);
    }
    uint8_t pad[64];
    uint8_t inner_hash[32];
    for (int i = 0; i < 64; ++i) pad[i] = (uint8_t)(key_block[i] ^ 0x36);
    {
        Sha256 h;
        h.update(pad, 64);
        h.update(msg, msg_len);
        h.final(inner_hash);
    }
    for (int i = 0; i < 64; ++i) pad[i] = (uint8_t)(key_block[i] ^ 0x5c);
    {
        Sha256 h;
        h.update(pad, 64);
        h.update(inner_hash, 32);
        h.final(out);
    }
    /* 尽力清掉 key 材料副本（编译器仍可能保留，属纵深）。 */
    volatile uint8_t* p = key_block;
    for (int i = 0; i < 64; ++i) p[i] = 0;
}

/* 定长比较：不因首个不同字节提前返回。 */
inline bool ct_equal(const uint8_t* a, const uint8_t* b, size_t len) {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}

}  // namespace kun_net_auth

#endif /* KUN_NET_AUTH_H */
