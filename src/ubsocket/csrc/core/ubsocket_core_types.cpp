/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include <arpa/inet.h>
#include <cstdio>

#include "ubsocket_core_types.h"

namespace ock {
namespace ubs {
namespace {

/* Longest possible LogInfo output is 122 chars, plus the terminator:
 * "local_fd=-2147483648, conn_id=18446744073709551615, peer_ip=255.255.255.255:65535,
 *  peer_fd=4294967295, peer_pid=4294967295" */
constexpr size_t kLogInfoSize = 256;

} // namespace

const char *Socket::LogInfo() const noexcept
{
    static thread_local char ctx[kLogInfoSize];
    const int n = snprintf(ctx, sizeof(ctx), "local_fd=%d, conn_id=%lu", Fd(), static_cast<unsigned long>(GetConnId()));
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(ctx)) {
        return ctx;
    }

    size_t len = static_cast<size_t>(n);
    const uint64_t addr_id = GetPeerAddrId();
    if (addr_id != 0) {
        char ip_str[INET_ADDRSTRLEN] = "unknown";
        in_addr address{};
        address.s_addr = htonl(static_cast<uint32_t>(addr_id >> 16));
        (void)inet_ntop(AF_INET, &address, ip_str, sizeof(ip_str));
        const int m =
            snprintf(ctx + len, sizeof(ctx) - len, ", peer_ip=%s:%u", ip_str, static_cast<unsigned>(addr_id & 0xFFFF));
        if (m <= 0 || static_cast<size_t>(m) >= sizeof(ctx) - len) {
            return ctx;
        }
        len += static_cast<size_t>(m);
    }

    /* peer_pid marks exchange-bound identity: pid 0 is never a user process, while fd 0 is a valid socket */
    if (GetPeerPid() == 0) {
        return ctx;
    }
    (void)snprintf(ctx + len, sizeof(ctx) - len, ", peer_fd=%u, peer_pid=%u", static_cast<unsigned>(GetPeerFd()),
                   static_cast<unsigned>(GetPeerPid()));
    return ctx;
}

const std::string &SocketStateToStr(const SocketState value)
{
    static std::string strings[SOCK_STATE_COUNT + 1L] = {
        "init", "raw_socket_established", "established", "shutdown", "closed", "connecting", "unknown"};
    if (SocketStateValid(value)) {
        return strings[value];
    }

    return strings[SOCK_STATE_COUNT];
}
const std::string &SocketProtocolToStr(SocketProtocol value)
{
    static std::string strings[static_cast<uint8_t>(SocketProtocol::COUNT) + 1L] = {"TCP", "URMA", "SHM", "UNKNOWN"};
    if (SocketProtocolValid(value)) {
        return strings[static_cast<uint8_t>(value)];
    }

    return strings[static_cast<uint8_t>(SocketProtocol::COUNT)];
}

const std::string &SocketCreateTypeToStr(SocketCreateType value)
{
    static std::string strings[SOCK_CREATE_TYPE_COUNT + 1L] = {"unknown", "listen", "client", "accept", "unknown"};
    if (SocketCreateTypeValid(value)) {
        return strings[value];
    }

    return strings[SOCK_CREATE_TYPE_COUNT];
}

bool SocketStateValid(SocketState value)
{
    return (value < SOCK_STATE_COUNT);
}

bool SocketProtocolValid(SocketProtocol value)
{
    return (value < SocketProtocol::COUNT);
}

bool SocketCreateTypeValid(SocketCreateType value)
{
    return (value < SOCK_CREATE_TYPE_COUNT);
}
} // namespace ubs
} // namespace ock