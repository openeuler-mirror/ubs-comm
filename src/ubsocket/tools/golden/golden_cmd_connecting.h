/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#ifndef UBS_COMM_GOLDEN_CMD_CONNECTING_H
#define UBS_COMM_GOLDEN_CMD_CONNECTING_H

#include <cstdint>
#include <ostream>
#include <string>
#include <unordered_set>

#include "golden_cmd.h"

namespace golden {
class SubCommandConnecting : public SubCommand {
public:
    SubCommandConnecting(const std::string &name, const ParamMap &params) : SubCommand(name, params) {}

protected:
    void SetRules() noexcept override;

    int DoParamByRule() noexcept override;

    int DoInitialize() noexcept override;

    int DoExecute() noexcept override;

    friend std::ostream &operator<<(std::ostream &os, const SubCommandConnecting &o)
    {
        os << "role: " << o.role_ << ", protocol: " << o.protocol_ << " (effective: " << o.effective_protocol_
           << "), ip: " << o.ip_ << ", port: " << o.port_ << ", thread count: " << o.thread_count_;
        if (o.has_device_name_) {
            os << ", device name: " << o.device_name_;
        }
        if (o.has_device_eid_index_) {
            os << ", device eid index: " << o.device_eid_index_;
        }
        return os;
    }

private:
    bool has_device_name_ = false;      /* whether --device-name was explicitly provided */
    bool has_device_eid_index_ = false; /* whether --device-eid-index was explicitly provided */
    std::string device_name_;
    int32_t device_eid_index_ = 0;
    std::string role_;
    std::string protocol_;           /* CLI protocol (ub|tcp|urma_rtp) */
    std::string effective_protocol_; /* normalized protocol (ub|tcp) */
    std::string ip_;
    int32_t port_ = 0;
    int32_t thread_count_ = 1; /* concurrent client threads (1 epoll + 1 connection per thread) */

    friend class UbsocketConnClient;
    friend class UbsocketConnServer;
};

class UbsocketConnClient {
public:
    explicit UbsocketConnClient(const SubCommandConnecting &cmd) noexcept : cmd_(cmd) {}

    int Run() noexcept;

private:
    const SubCommandConnecting &cmd_;
};

class UbsocketConnServer {
public:
    explicit UbsocketConnServer(const SubCommandConnecting &cmd) noexcept : cmd_(cmd) {}
    ~UbsocketConnServer();

    int Run() noexcept;

private:
    struct ServerStats {
        uint64_t total_accepted = 0;
        uint64_t total_urma = 0;
        uint64_t total_tcp = 0;
        uint64_t proto_unknown = 0;
        uint64_t register_failed = 0;
        uint64_t peak_active = 0;
    };

    int SetupListenSocket() noexcept;
    void PrintBanner() const noexcept;
    int DrainAcceptQueue(bool expect_urma, ServerStats &stats) noexcept;
    void DrainClientRead(int fd, bool expect_urma, uint8_t *buf, size_t buf_size) noexcept;
    void DetachAndCloseFd(int fd) noexcept;
    void CloseClientFd(int fd) noexcept;
    void CloseAll() noexcept;

private:
    const SubCommandConnecting &cmd_;
    int listen_fd_ = -1;
    int epoll_fd_ = -1;
    std::unordered_set<int> active_fds_;
};
} // namespace golden

#endif // UBS_COMM_GOLDEN_CMD_CONNECTING_H
