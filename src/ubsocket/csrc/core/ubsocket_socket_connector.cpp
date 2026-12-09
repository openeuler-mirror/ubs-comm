/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-hcom is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include "ubsocket_socket_connector.h"

#include <netinet/tcp.h>

#include "common/ubsocket_common_includes.h"
#include "ubsocket_raw_socket.h"
#include "ubsocket_socket.h"
#include "ubsocket_socket_helper.h"

namespace ock {
namespace ubs {

// ======================== ConnectorOps 基类共用方法 ========================

Result ConnectorOps::DoTcpConnect(int new_fd, const struct sockaddr *address, socklen_t address_len,
                                  const SocketPtr &sock)
{
    Result ret = DoConnectViaHandshakeOpt(sock, address, address_len);

    if (address != nullptr) {
        std::string peer_ip = SocketConnHelper::ExtractIpFromSockAddr(address);
        conn_info.peer_ip = peer_ip;
        conn_info.peer_fd = new_fd;
    }

    // TODO: m_tx_use_tcp || m_rx_use_tcp 如何处理
    if (sock->State() == SOCK_STAT_RAW_ESTABLISHED || !SocketConnHelper::IsUbsConnection(new_fd)) {
        return ret;
    }

    if (ret == UBS_OK) {
        UBS_VLOG_DEBUG("tcp connect succeed, ip %s port %d fd %d\n", conn_info.peer_ip.c_str(),
                       SocketConnHelper::ExtractPortFromSockAddr(address), new_fd);
    } else {
        /* fd是非阻塞套接字
         * 1. 第一次调用connect返回-1，errno为EINPROGRESS，网络正在建连；
         * 2. 若未建连状态下，第n次对fd调用connect，n>=2，返回-1，errno为EALREADY；
         * 3. 若建连成功，且当前不是第二次调connect，返回-1，errno为EISCONN；否则返回0（非阻塞套接字）
         *
         * 若ret = 0 或者errno 是EISCONN，tcp连接已完成，则执行DoConnect，且需要等待连接完成再返回，
         * 若errno是EINPROGRESS/EALREADY，fd最终会变为连接状态，则执行DoConnect，且不需要等待ub连接完成
         * 若errno是EINTR/EADDRNOTAVAIL/EHOSTUNREACH等错误码，tcp连接失败，则不执行DoConnect，保持原错误码直接返回上层
         */
        if (errno == EINPROGRESS || errno == EALREADY) {
            UBS_VLOG_DEBUG("tcp connect inprogress:%s, fd %d\n", Func::Error2Str(errno), new_fd);
            // 内核选项建链场景：fd是非阻塞套接字，调用connect返回-1，errno为EINPROGRESS，网络正在建连，需修正ret
            ret = UBS_OK;
        } else if (errno != EISCONN) {
            UBS_SLOG_ERR("connect() failed and TCP setup aborts without DoConnect; return the error to the caller. ( "
                         << "ret=" << ret << ", errno=" << errno << ", errmsg=" << Func::Error2Str(errno)
                         << ", fd=" << new_fd << " )");
            return ret;
        }
    }

    int tcpNoDelayRet = SocketConnHelper::SetTcpNoDelay(new_fd);
    if (tcpNoDelayRet != 0) {
        UBS_SLOG_WARN("SetTcpNoDelay failed and latency may be higher; connection proceeds but Nagle may apply. ( "
                      << "fd=" << new_fd << ", ret=" << tcpNoDelayRet << ", errno=" << errno << " )");
    }
    bool is_blocking = SocketConnHelper::IsBlocking(raw_fd_);
    if (!is_blocking) {
        // set non_blocking to apply timeout by chrono(send/recv can be returned immediately)
        SocketConnHelper::SetNonBlocking(new_fd);
    }

    return ret;
}

Result ConnectorOps::DoConnectViaHandshakeOpt(const SocketPtr &sock, const struct sockaddr *address,
                                              socklen_t address_len)
{
    (void)sock;
    int opt = 1;
    int ret = LibcApi::setsockopt(raw_fd_, IPPROTO_TCP, TCP_UB_SOCKET_HANDSHAKE, &opt, sizeof(opt));
    if (ret < 0 && (errno == ENOPROTOOPT || errno == EOPNOTSUPP)) {
        UBS_VLOG_INFO("UB handshake socket option not supported, fallback to plain TCP.\n");
    }
    ret = LibcApi::connect(raw_fd_, address, address_len);
    UBS_VLOG_DEBUG("Connect with UB handshake socket option. fd %d\n", raw_fd_);
    return ret;
}

// ======================== Connector 基础方法 ========================
int Connector::Connect(SocketPtr &sock, const struct sockaddr *address, socklen_t address_len)
{
    if (UNLIKELY(connector_ops_ == nullptr)) {
        UBS_VLOG_INFO("Un-reachable path, connector ops is null");
        errno = EISCONN;
        return -1;
    }

    if (UNLIKELY(sock.Get() == nullptr)) {
        UBS_VLOG_INFO("Un-reachable path, param socket is null");
        errno = ECONNREFUSED;
        return -1;
    }

    PROF_START(CORE_CONNECT);
    bool is_blocking = SocketConnHelper::IsBlocking(raw_fd_);

    Result ret = connector_ops_->PrepareConnect(raw_fd_, address, address_len, sock);
    if (ret != UBS_OK) {
        PROF_END(CORE_CONNECT, false);
        if (ret != -1) {
            errno = ECONNREFUSED;
        }
        return -1;
    }
    sock->SetPeerAddrId(SocketConnHelper::PackSockAddrToId(address));

    ret = connector_ops_->Negotiate(raw_fd_, sock);
    if (ret == UBS_OK) {
        ret = connector_ops_->CreateSocketResources(sock);
    }

    if (is_blocking) {
        SocketConnHelper::SetBlocking(raw_fd_);
    }

    if (ret != UBS_OK && IsDegradable(ret)) {
        ret = RawSocket::SetRawSocket(raw_fd_, SOCK_CREATE_TYPE_CONNECT);
        if (ret != UBS_OK) {
            PROF_END(CORE_CONNECT, false);
            errno = ECONNREFUSED;
            return -1;
        }
        UBS_SLOG_INFO("UBSocket degraded this connection to TCP after the URMA path failed, so traffic continues over "
                      "TCP; check negotiate/version/path logs if URMA was expected. ( "
                      << sock->LogInfo() << " )");
        return UBS_OK;
    }

    connector_ops_->conn_info.type_fd = 1;
    sock->create_type_ = SOCK_CREATE_TYPE_CONNECT;

    if (ret != UBS_OK) {
        const int error = (errno == ETIMEDOUT) ? ETIMEDOUT : ECONNREFUSED;
        PROF_END(CORE_CONNECT, false);
        errno = error;
        return -1;
    }
    sock->RecordConnectionStats(true);
    PROF_END(CORE_CONNECT, true);
    return UBS_OK;
}

Connector::~Connector() = default;
} // namespace ubs
} // namespace ock
