/**
 * net_auth.h — TCP 数据面 PSK 挑战-应答的密码学原语（④ R7）。
 *
 * R13 起实现单源在 include/net_auth_c.h（C 兼容头，
 * discovery beacon 签名共用同一份 SHA-256/HMAC/定长
 * 比较）；本文件只保留 C++ namespace 薄 wrapper，
 * 调用方口径不变。能力边界见 net_auth_c.h 与
 * network_transport.h（只证明持钥、不加密、无信道
 * 绑定、同钥不分身份）。
 */
#ifndef KUN_NET_AUTH_H
#define KUN_NET_AUTH_H

#include "net_auth_c.h"

#include <cstddef>
#include <cstdint>

namespace kun_net_auth {

inline void sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
    kun_net_auth_sha256(data, len, out);
}

inline void hmac_sha256(const uint8_t* key, size_t key_len,
                        const uint8_t* msg, size_t msg_len,
                        uint8_t out[32]) {
    kun_net_auth_hmac_sha256(key, key_len, msg, msg_len, out);
}

inline bool ct_equal(const uint8_t* a, const uint8_t* b, size_t len) {
    return kun_net_auth_ct_equal(a, b, len);
}

}  // namespace kun_net_auth

#endif /* KUN_NET_AUTH_H */
