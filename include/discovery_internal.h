#ifndef DISCOVERY_INTERNAL_H
#define DISCOVERY_INTERNAL_H

/**
 * @file discovery_internal.h
 * @brief discovery 内部接口（仅供本仓测试与故障注入负例使用）
 *
 * 把 recv 线程的单包处理拆出来，使伪造/畸形 beacon 的拒绝路径
 * 可在无组播环境下确定性测试。非公开 API，签名可随实现演进。
 */

#include "discovery.h"
#include <stdint.h>
#include <stddef.h>
#include <netinet/in.h>

#ifdef __cplusplus
extern "C" {
#endif

/** v2 签名尾部解析结果（结构层，不含验签结论）。 */
typedef struct {
    uint8_t  version;     /**< 1=未签名，2=签名 */
    uint64_t boot_id;     /**< v2 发送方代际标识，非零 */
    uint64_t seq;         /**< v2 单调序号，非零 */
    size_t   signed_len;  /**< HMAC 覆盖的包前缀长度（len-32） */
    uint8_t  hmac[32];
} DiscoveryBeaconAuth;

/** 严格解析 beacon：精确长度/版本/类型/字符串终止全校验。
 *  成功返回 0 并填充 msg_type/node；任何不合规返回负值。
 *  注意：结构解析 only，v2 在此不验签——验签与防重放
 *  在 discovery_handle_packet（须持 dm 的子钥与缓存），
 *  单独调用本函数不得当作已认证。 */
int discovery_deserialize_beacon(const uint8_t* buf, size_t len,
                                 uint8_t* msg_type, NodeInfo* node);

/** 同上，并回填签名尾部（auth 可为 NULL）。 */
int discovery_deserialize_beacon_ex(const uint8_t* buf, size_t len,
                                    uint8_t* msg_type, NodeInfo* node,
                                    DiscoveryBeaconAuth* auth);

/** 按 dm 当前口径序列化一包 beacon（配钥 v2 签名并
 *  消耗一个 seq，未配钥 v1）。返回长度或负值。 */
int discovery_serialize_beacon(DiscoveryManager* dm, uint8_t msg_type,
                               uint8_t* buf, size_t buf_size);

/** 测试钩子（非公开 API）：把防重放缓存全部条目的
 *  时钟一并老化 age_ms，使保留期/静默窗可确定性
 *  测试。生产路径不得调用。 */
void discovery_test_age_replay_cache(DiscoveryManager* dm,
                                     uint64_t age_ms);

/** 处理一个收到的 beacon 包（recv 线程同款路径）。
 *  from 为 UDP 源地址；源 IP 以 from 为准，不信包内字段。 */
void discovery_handle_packet(DiscoveryManager* dm, const uint8_t* buf,
                             size_t len, const struct sockaddr_in* from);

#ifdef __cplusplus
}
#endif

#endif /* DISCOVERY_INTERNAL_H */
