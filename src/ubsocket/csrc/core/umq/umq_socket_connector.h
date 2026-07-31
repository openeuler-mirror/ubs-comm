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
#ifndef UBS_COMM_UMQ_SOCKET_CONNECTOR_H
#define UBS_COMM_UMQ_SOCKET_CONNECTOR_H

#include "core/ubsocket_socket_connector.h"
#include "core/umq/umq_socket.h"

namespace ock {
namespace ubs {
namespace umq {

// 基于 umq 的 connector 实现层
class UmqConnectorOps : public ConnectorOps {
public:
    UmqConnectorOps(int fd)
    {
        raw_fd_ = fd;
    }
    ~UmqConnectorOps() = default;

    Result PrepareConnect(int new_fd, const struct sockaddr *address, socklen_t address_len,
                          const SocketPtr &sock) override;
    Result Negotiate(int new_fd, const SocketPtr &sock) override;
    Result CreateSocketResources(const SocketPtr &sock) override;
    void DestroySocketResources() override;

    struct UmqConnInfo : public ConnInfo {
        umq_eid_t peer_eid{};         // 对端 EID
        umq_eid_t peer_bonding_eid{}; // 对端 bonding 设备 EID
        umq_eid_t bonding_eid{};      // 本端 bonding 设备 EID
        umq_eid_t conn_eid{};         // 本端 EID
    };
    UmqConnInfo umq_conn_info_;

private:
    // ======================== 建链辅助方法 ========================
    Result BuildNegotiateReq(NegotiateReq *req, const UmqSocketPtr &umq_socket);
    Result BuildNegotiateReqBuffer(uint8_t *buf, const UmqSocketPtr &umq_socket, int &buf_len);
    Result ConnectNegotiate(const UmqSocketPtr &umq_socket);
    Result DoUbConnect(const UmqSocketPtr &umq_socket, umq_used_ports_t &used_ports);
    Result DoUbConnectRetry(SocketPtr socketPtr, Result &ack_ret, Result &peer_ret);
    Result CheckRouteDevAddForConnect(const umq_eid_t &conn_eid, const UmqSocketPtr &umq_socket);

    uint32_t GetTargetChipId(const std::vector<uint32_t> &socket_ids, const std::vector<uint32_t> &chip_id_list,
                             int processSocketId);
    Result ConnectViaHandshakeOpt(const SocketPtr &sock, const struct sockaddr *address, socklen_t address_len);
    Result ConnectViaTfo(const SocketPtr &sock, const struct sockaddr *address, socklen_t address_len);
    void PrintSocketsInfo();

    // ======================== 成员变量 ===========================
    bool use_round_robin_ = true;
    int peer_socket_id_ = -1;                   // 对端socket id
    std::vector<uint32_t> peer_all_socket_ids_; // 对端所有socket id
    umq_topo_type_t topo_type_ = UMQ_TOPO_TYPE_FULLMESH_1D;
    // retry & degrade
    bool degradable_ = false;
    OtherRouteMessage other_route_message_;
    UBHandshakeState retry_state_ = UBHandshakeState::kSTART;
};
using UmqConnectorOpsPtr = Ref<UmqConnectorOps>;

} // namespace umq
} // namespace ubs
} // namespace ock
#endif
