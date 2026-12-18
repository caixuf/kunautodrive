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

/** 严格解析 beacon：精确长度/版本/类型/字符串终止全校验。
 *  成功返回 0 并填充 msg_type/node；任何不合规返回负值。 */
int discovery_deserialize_beacon(const uint8_t* buf, size_t len,
                                 uint8_t* msg_type, NodeInfo* node);

/** 处理一个收到的 beacon 包（recv 线程同款路径）。
 *  from 为 UDP 源地址；源 IP 以 from 为准，不信包内字段。 */
void discovery_handle_packet(DiscoveryManager* dm, const uint8_t* buf,
                             size_t len, const struct sockaddr_in* from);

#ifdef __cplusplus
}
#endif

#endif /* DISCOVERY_INTERNAL_H */
