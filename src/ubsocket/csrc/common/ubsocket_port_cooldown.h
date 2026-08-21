/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FITNESS FOR A
 * PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef UBSOCKET_PORT_COOLDOWN_H
#define UBSOCKET_PORT_COOLDOWN_H

#include <cstdint>
#include <unordered_map>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_leaky_singleton.h"
#include "common/ubsocket_lock.h"
#include "umq_types.h"

namespace ock {
namespace ubs {

/**
 * @brief 端口冷却管理器
 *
 * 在CLOS组网场景下，umq_bind() 需要主备端口都可用，否则会失败且耗时分钟级。本管
 * 理器用于在数据面探测到端口致命故障后，将 (对端IP, 端口) 加入冷却期，重建连接时
 * 自动避开这些已知故障的端口，让重试直接降级到 TCP。
 *
 * 冷却粒度为 (peer IPv4, port)：同一个端口到对端A故障，不会连累到对端B。当拿不到
 * 对端IP时，归一化结果为0，退化为按端口全局冷却（旧行为）。
 */
class PortCooldownManager : public LeakySingleton<PortCooldownManager> {
    friend LeakySingleton<PortCooldownManager>;

public:
    ~PortCooldownManager()
    {
        LockRegistry::LOCK_OPS.destroy(mtx_);
    }

    static uint32_t GetCooldownSec()
    {
        return GlobalSetting::UBS_PORT_COOLDOWN_SEC;
    }

    /**
     * @brief 查询 (对端IP, 端口) 是否处于冷却期
     *
     * @param peer_ip 对端 IPv4 字符串（内部会做归一化）
     * @param port 端口ID（umq_port_id_t类型）
     * @return true: 端口在冷却期内，应避免使用; false: 端口可用
     *
     * 注意：每次调用时会自动清理已过期的冷却条目（懒清理策略）
     */
    static bool IsPortInCooldown(const char *peer_ip, const umq_port_id_t &port)
    {
        return Instance().IsPortInCooldownImpl(NormalizeIpv4(peer_ip), port);
    }

    /**
     * @brief 标记 (对端IP, 端口) 进入冷却期
     *
     * 将指定端口加入冷却期，冷却到期时间 = 当前时间 + GetCooldownSec()
     * 冷却期内的端口应被建连重试逻辑避开。
     *
     * @param peer_ip 对端 IPv4 字符串（内部会做归一化）
     * @param port 端口ID（umq_port_id_t类型）
     */
    static void MarkPortInCooldown(const char *peer_ip, const umq_port_id_t &port)
    {
        return Instance().MarkPortInCooldownImpl(NormalizeIpv4(peer_ip), port);
    }

private:
    PortCooldownManager() : mtx_(LockRegistry::LOCK_OPS.create(LT_EXCLUSIVE)) {}

    /**
     * @brief 将点分十进制 IPv4 字符串归一化为网络序 32bit 整数
     *
     * @param peer_ip 点分十进制 IPv4 字符串；nullptr/空串/IPv6/非法串返回 0
     * @return uint32_t in_addr.s_addr（网络序）；0 表示缺失/无法识别，此时 key
     *                 退化为按端口全局冷却，兼容旧行为
     */
    static uint32_t NormalizeIpv4(const char *peer_ip);

    /**
     * @brief 生成 (peer IPv4, port) 的 64bit key
     *
     * 位布局：
     *   高32位 = peer IPv4（网络序 s_addr）
     *   低24位 = chip_id(8bit) | die_id(8bit) | port_idx(8bit)，reserved 字段不参与
     *   中间 bit[24,31] 保留为 0
     *
     * @param peer_ipv4_net NormalizeIpv4 的返回值（网络序）
     * @param port 端口ID
     */
    static uint64_t MakeKey(uint32_t peer_ipv4_net, const umq_port_id_t &port)
    {
        const uint32_t portHash = (static_cast<uint32_t>(port.bs.chip_id) << 16) |
                                  (static_cast<uint32_t>(port.bs.die_id) << 8) |
                                  static_cast<uint32_t>(port.bs.port_idx);
        return (static_cast<uint64_t>(peer_ipv4_net) << 32) | static_cast<uint64_t>(portHash);
    }

    bool IsPortInCooldownImpl(uint32_t peer_ipv4_net, const umq_port_id_t &port);
    void MarkPortInCooldownImpl(uint32_t peer_ipv4_net, const umq_port_id_t &port);

    // 冷却状态存储：(peer IPv4 << 24 | port_hash) -> 冷却起始时间
    std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> port_cooldown_map_;
    u_mutex_t *mtx_ = nullptr;
};

} // namespace ubs
} // namespace ock

#endif // UBSOCKET_PORT_COOLDOWN_H