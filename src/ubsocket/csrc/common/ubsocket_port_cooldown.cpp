/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FITNESS FOR A
 * PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include "ubsocket_port_cooldown.h"

#include <arpa/inet.h>
#include <chrono>

#include "ubsocket_logger.h"

namespace ock {
namespace ubs {

uint32_t PortCooldownManager::NormalizeIpv4(const char *peer_ip)
{
    if (peer_ip == nullptr || peer_ip[0] == '\0') {
        UBS_VLOG_WARN("NormalizeIpv4: empty peer_ip, fallback to global port cooldown\n");
        return 0;
    }
    struct in_addr addr {};
    if (inet_pton(AF_INET, peer_ip, &addr) != 1) {
        UBS_VLOG_WARN("NormalizeIpv4: invalid peer_ip '%s', fallback to global port cooldown\n", peer_ip);
        return 0;
    }
    return static_cast<uint32_t>(addr.s_addr);
}

bool PortCooldownManager::IsPortInCooldownImpl(uint32_t peer_ipv4_net, const umq_port_id_t &port)
{
    auto now = std::chrono::steady_clock::now();
    auto duration = std::chrono::seconds(GetCooldownSec());

    Locker lock(mtx_);

    const uint64_t key = MakeKey(peer_ipv4_net, port);
    auto it = port_cooldown_map_.find(key);
    if (it == port_cooldown_map_.end()) {
        return false;
    }
    // 命中条目：未过期则仍在冷却中；已过期则移除该条目并视为未冷却
    if (now > it->second + duration) {
        port_cooldown_map_.erase(it);
        return false;
    }
    return true;
}

void PortCooldownManager::MarkPortInCooldownImpl(uint32_t peer_ipv4_net, const umq_port_id_t &port)
{
    Locker lock(mtx_);
    const uint64_t key = MakeKey(peer_ipv4_net, port);
    port_cooldown_map_[key] = std::chrono::steady_clock::now();
}

} // namespace ubs
} // namespace ock