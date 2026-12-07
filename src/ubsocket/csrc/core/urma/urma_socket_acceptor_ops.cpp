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
#include "urma_socket_acceptor_ops.h"

#include <arpa/inet.h>
#include <unistd.h>

#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_version.h"
#include "core/ubsocket_socket_helper.h"
#include "urma_setting.h"
#include "urma_socket.h"
#include "urma_jetty_path_pool.h"

namespace ock {
namespace ubs {
namespace urma {

UrmaAcceptorOps::UrmaAcceptorOps(int listen_fd)
{
    fd = listen_fd;
}

UrmaAcceptorOps::~UrmaAcceptorOps()
{
    DestroySocketResources();
}

Result UrmaAcceptorOps::PrepareConnect(int new_fd)
{
    (void)new_fd;
    return UBS_OK;
}

int UrmaAcceptorOps::ValidateProtocol(int fd, uint64_t &protocol_negotiation, ssize_t &protocol_negotiation_recv_size)
{
    (void)protocol_negotiation;
    (void)protocol_negotiation_recv_size;
    /* 非 TFO 模式：urma 控制面协商报文无 magic，无需校验 */
    if (GlobalSetting::UBS_HAND_SHAKE_MODE != UBHandshakeMode::TFO) {
        return 0;
    }
    /* TFO 模式：客户端 BuildTfoPayload 在 SYN 中仅携带前导 magic(8B)（版本协商走 req body 的
     * peer_version），复用基类校验 magic(8B) */
    return AcceptorOps::ValidateProtocol(fd, protocol_negotiation, protocol_negotiation_recv_size);
}

uint32_t NegotiateConnFlag(uint32_t peer_flag)
{
    uint32_t ret_flag = 0;
    ret_flag |= GlobalSetting::UBS_ENABLE_DEGRADE ? (peer_flag & URMA_SOCKET_MASK_DEGRADE) : 0;
    ret_flag |= GlobalSetting::UBS_BACKUP_LINK_ENABLED ? (peer_flag & URMA_SOCKET_MASK_LINK_SWITCH) : 0;
    return ret_flag;
}

void UrmaAcceptorOps::CleanStaleSock(uint64_t stale_conn_id, Socket *cur_sock)
{
    ArraySet<Socket>::GetInstance().ForEach([&](int stale_fd, Socket *stale_sock) {
        if (stale_sock == nullptr || stale_sock->Type() != SocketProtocol::URMA ||
            stale_sock->create_type_ != SOCK_CREATE_TYPE_ACCEPT || stale_sock == cur_sock || stale_fd == cur_sock->Fd()) {
            return;
        }
        auto *stale_urma = RefStaticCastToRaw<UrmaSocket, Socket>(stale_sock);
        if (stale_urma->GetConnId() != stale_conn_id ||
            stale_urma->State() == SocketState::SOCK_STAT_BROKEN) {
            return;
        }
        stale_urma->State(SocketState::SOCK_STAT_BROKEN);
        LibcApi::shutdown(stale_fd, SHUT_RD);
        stale_urma->NotifySocketReadable();
        UBS_VLOG_TRACE("negotiate fd=%d, stale conn_id=%lu cleaned, stale fd=%d", fd,
                       (unsigned long)stale_conn_id, stale_fd);
    });
}

Result UrmaAcceptorOps::Negotiate(SocketPtr socketPtr)
{
    UrmaSocket *urma_sock = RefStaticCastToRaw<UrmaSocket>(socketPtr);
    if (urma_sock == nullptr) {
        UBS_SLOG_ERR("URMA accept negotiate received a non-URMA socket object, so handshake aborts; check socket "
                     "creation and type. ( "
                     << "local_fd=" << fd << " )");
        return UBS_INVALID_PARAM;
    }

    /* 版本协商统一使用 req body 中的 peer_version（TFO 的 SYN 前导仅携带 magic，不再携带 version） */
    UrmaNegotiateReq req = {};
    Result ret = SocketConnHelper::RecvLengthPrefixed(fd, &req, sizeof(req), NEGOTIATE_ACCEPT_TIMEOUT_MS);
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("URMA accept negotiate failed to receive the client request frame, so handshake aborts; check peer "
                     "connectivity and timeout. ( "
                     << "size=" << sizeof(req) << ", ret=" << ret << ", " << urma_sock->LogInfo() << " )");
        return ret;
    }

    UBSVersion local_version = UBS_PROTOCOL_VERSION;
    UBSVersion peer_version(req.peer_version);
    UBSVersion negotiated;
    VersionCheckResult ver_result = local_version.Negotiate(peer_version, negotiated);
    if (ver_result == VersionCheckResult::kMajorMismatch) {
        /* negotiated_version 发本端版本号，供对端 ValidateNegotiated 判定降级 */
        UBS_SLOG_ERR("URMA accept negotiate found a major protocol version mismatch, so the server will notify the peer "
                     "to degrade to TCP; expect TCP fallback if degradation is enabled. ( "
                     << urma_sock->LogInfo() << " )");
        UrmaNegotiateRsp rsp = {};
        rsp.negotiated_version = local_version.GetWhole();
        rsp.selected_context_index = -1; /* mismatch 通知不携带 context，对齐正常路径 -1 表示无 context 的约定 */
        ret = SocketConnHelper::SendLengthPrefixed(fd, &rsp, sizeof(rsp), NEGOTIATE_ACCEPT_TIMEOUT_MS);
        if (ret != UBS_OK) {
            UBS_SLOG_ERR("URMA accept negotiate failed to send the version-mismatch reply, so the peer cannot complete "
                         "degradation handoff and setup aborts. ( "
                         << "ret=" << ret << ", " << urma_sock->LogInfo() << " )");
            return ret;
        }
        return UBS_TCP_EXCHANGE | UBS_DEGRADABLE_MASK;
    }

    auto contextPool = UrmaBackend::Instance().GetContextPoll();
    const uint32_t localSuperPodId = contextPool == nullptr ? 0 : contextPool->SuperPodId();
    if (req.super_pod_id != localSuperPodId) {
        UBS_SLOG_WARN("URMA accept negotiate found a SuperPod ID mismatch. ( "
                      << "peer_super_pod_id=" << req.super_pod_id << ", local_super_pod_id=" << localSuperPodId
                      << ", " << urma_sock->LogInfo() << " )");
        UrmaNegotiateRsp rsp = {};
        rsp.ret_code = URMA_NEGOTIATE_SUPER_POD_MISMATCH;
        rsp.negotiated_version = negotiated.GetWhole();
        rsp.selected_context_index = -1; /* mismatch 通知不携带 context */
        ret = SocketConnHelper::SendLengthPrefixed(fd, &rsp, sizeof(rsp), NEGOTIATE_ACCEPT_TIMEOUT_MS);
        if (ret != UBS_OK) {
            UBS_SLOG_ERR("URMA accept negotiate failed to send the SuperPod ID mismatch reply. ( "
                         << "ret=" << ret << ", " << urma_sock->LogInfo() << " )");
            return ret;
        }
        return UBS_TCP_EXCHANGE | UBS_DEGRADABLE_MASK;
    }
    uint32_t negotiated_version = negotiated.GetWhole();

    urma_sock->SetTransMode(std::min(req.trans_mode, UrmaSetting::UBS_TRANS_MODE));
    urma_sock->SetSocketFlags(NegotiateConnFlag(req.conn_flag));
    urma_sock->SetConnId(UrmaBackend::Instance().AllocConnId());

    if (req.last_conn_id != 0) {
        CleanStaleSock(req.last_conn_id, urma_sock);
    }

    UrmaNegotiateRsp rsp = {};
    int32_t selected_path_id = 0;
    int32_t local_active_index = -1;
    auto nego_ctx = contextPool->SelectPath(req.path_cooling_mask, req.client_physical_cpu_id, &selected_path_id,
                                            &local_active_index);
    if (nego_ctx != nullptr) {
        urma_sock->context_ = nego_ctx;
        urma_sock->SetPathInfo(selected_path_id, local_active_index);
        char path_text[URMA_PATH_TEXT_SIZE];
        UrmaJettyPathPool::FormatPath(selected_path_id, path_text, sizeof(path_text));
        UBS_VLOG_DEBUG("path applied: role=server fd=%d conn_id=%lu %s eid=" EID_FMT, fd,
                       static_cast<unsigned long>(urma_sock->GetConnId()), path_text,
                       EID_ARGS(nego_ctx->EidInfo().eid));
    }

    uint32_t local_send_kb = UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB;
    uint32_t local_recv_kb = UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB;
    if (req.send_buf_kb != local_send_kb || req.recv_buf_kb != local_recv_kb) {
        UBS_SLOG_WARN("URMA accept negotiate rejected mismatched buffer sizes, so the server refuses URMA and returns an "
                      "error response; align UBS_CONNECTS_BUF settings on both ends. ( "
                      << "peer_send_kb=" << req.send_buf_kb << ", peer_recv_kb=" << req.recv_buf_kb
                      << ", local_send_kb=" << local_send_kb << ", local_recv_kb=" << local_recv_kb << ", "
                      << urma_sock->LogInfo() << " )");
        rsp.ret_code = -1;
        rsp.negotiated_version = negotiated_version;
        rsp.selected_context_index = -1;
        rsp.conn_flag = 0;
        ret = SocketConnHelper::SendLengthPrefixed(fd, &rsp, sizeof(rsp), NEGOTIATE_ACCEPT_TIMEOUT_MS);
        if (ret != UBS_OK) {
            UBS_SLOG_ERR("URMA accept negotiate failed to send the buffer-size mismatch reply, so setup aborts without "
                         "informing the peer. ( "
                         << "ret=" << ret << ", " << urma_sock->LogInfo() << " )");
            return ret;
        }
        return UBS_UB_ACCEPT;
    }

    rsp.ret_code = 0;
    rsp.negotiated_version = negotiated_version;
    rsp.trans_mode = urma_sock->trans_mode;
    rsp.send_buf_kb = local_send_kb;
    rsp.recv_buf_kb = local_recv_kb;
    rsp.conn_flag = urma_sock->socket_flags;
    rsp.selected_context_index = -1; /* deprecated */
    rsp.selected_path_id = selected_path_id;
    rsp.conn_id = urma_sock->GetConnId();

    ret = SocketConnHelper::SendLengthPrefixed(fd, &rsp, sizeof(rsp), NEGOTIATE_ACCEPT_TIMEOUT_MS);
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("URMA accept negotiate failed to send the success reply frame, so the client cannot proceed and "
                     "handshake aborts. ( "
                     << "rsp_size=" << sizeof(rsp) << ", ret_code=" << rsp.ret_code
                     << ", send_buf_kb=" << rsp.send_buf_kb << ", recv_buf_kb=" << rsp.recv_buf_kb << ", ret=" << ret
                     << ", " << urma_sock->LogInfo() << " )");
        return ret;
    }
    if (nego_ctx == nullptr) {
        UBS_SLOG_WARN("URMA accept negotiate found no usable jetty path, so URMA setup cannot continue and the "
                      "connection may degrade to TCP if allowed. ( "
                      << "selected_path_id=" << rsp.selected_path_id << ", " << urma_sock->LogInfo() << " )");
        return UBS_TCP_EXCHANGE | SocketMaskToErrnoFlag(urma_sock->socket_flags);
    }
    UBS_VLOG_TRACE("negotiate fd=%d, buf_size(%u, %u) eid(%lx, %lx) path=%d", fd, rsp.send_buf_kb, rsp.recv_buf_kb,
                   urma_sock->context_->EidInfo().eid.in6.subnet_prefix,
                   urma_sock->context_->EidInfo().eid.in6.interface_id, selected_path_id);
    return UBS_OK;
}

Result UrmaAcceptorOps::CreateSocketResources(SocketPtr socketPtr)
{
    UrmaSocket *urma_sock = RefStaticCastToRaw<UrmaSocket>(socketPtr);
    if (urma_sock == nullptr) {
        return UBS_INVALID_PARAM;
    }

    /* 根据协商后的 buf_size 初始化 send/recv ring buffer（两端已校验一致，等于 UBS_CONNECTS_BUF_DEFAULT_KB） */
    Result buf_ret = urma_sock->InitBufs(UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB);
    if (UNLIKELY(buf_ret != UBS_OK)) {
        UBS_SLOG_ERR("URMA accept CreateSocketResources failed to initialize ring buffers, so resource setup aborts and "
                     "the connection cannot be established. ( "
                     << "ret=" << buf_ret << ", " << urma_sock->LogInfo() << " )");
        return buf_ret;
    }

    auto res = urma_sock->GenerateSocketCommOps(socketPtr);
    if (UNLIKELY(res != UBS_OK)) {
        UBS_SLOG_ERR("URMA accept CreateSocketResources failed to generate socket comm ops, so resource exchange "
                     "cannot start and setup aborts. ( "
                     << "ret=" << res << ", " << urma_sock->LogInfo() << " )");
        return res;
    }

    return urma_sock->ExchangeSocketResources(true, ConnRole::kServer);
}

void UrmaAcceptorOps::DestroySocketResources() {}

} // namespace urma
} // namespace ubs
} // namespace ock
