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
#include "urma_socket_connector_ops.h"

#include <arpa/inet.h>
#include <unistd.h>

#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_version.h"
#include "core/ubsocket_socket_helper.h"
#include "urma_jetty_path_pool.h"
#include "urma_socket.h"

namespace ock {
namespace ubs {
namespace urma {

UrmaConnectorOps::UrmaConnectorOps(int fd)
{
    raw_fd_ = fd;
}

UrmaConnectorOps::~UrmaConnectorOps()
{
    DestroySocketResources();
}

Result UrmaConnectorOps::BuildTfoPayload(uint8_t *buf, int &buf_len, const SocketPtr &sock)
{
    /* SYN 前导仅携带 magic(8B) 用于协议识别；版本协商统一走 req body 的 peer_version */
    int offset = 0;
    uint64_t magic = CONTROL_PLANE_PROTOCOL_NEGOTIATION;
    memcpy(buf + offset, &magic, sizeof(magic));
    offset += sizeof(magic);

    buf_len = offset;
    (void)sock;
    return UBS_OK;
}

Result UrmaConnectorOps::PrepareConnect(int new_fd, const struct sockaddr *address, socklen_t address_len,
                                        const SocketPtr &sock)
{
    Result ret = DoTcpConnect(new_fd, address, address_len, sock);
    if (ret != UBS_OK) {
        UBS_VLOG_ERR("urma socket connect tcp failed: %d", ret);
        return ret;
    }
    raw_fd_ = new_fd;
    SocketConnHelper::SetTcpNoDelay(new_fd);
    conn_info.peer_ip = SocketConnHelper::ExtractIpFromSockAddr(address);
    if (sock != nullptr && address != nullptr && address->sa_family == AF_INET) {
        auto *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
        const auto *addr_in = reinterpret_cast<const sockaddr_in *>(address);
        urma_sock->SetDstIp(ntohl(addr_in->sin_addr.s_addr));
    }
    conn_info.create_time = std::chrono::system_clock::now();
    conn_info.type_fd = 1;
    UBS_VLOG_TRACE("prepare connect fd=%d, ip=%s, create_time=%lu", raw_fd_, conn_info.peer_ip.c_str(),
                   conn_info.create_time);
    return UBS_OK;
}

Result UrmaConnectorOps::Negotiate(int new_fd, const SocketPtr &sock)
{
    (void)new_fd;
    UrmaSocket *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
    if (UNLIKELY(urma_sock == nullptr)) {
        UBS_VLOG_ERR("negotiate fd=%d, socket not urma-socket.");
        return UBS_INVALID_PARAM;
    }

    UBSVersion local_version = UBS_PROTOCOL_VERSION;
    UrmaNegotiateReq req = {};
    req.peer_version = local_version.GetWhole();
    req.trans_mode = UrmaSetting::UBS_TRANS_MODE;
    req.send_buf_kb = UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB;
    req.recv_buf_kb = UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB;
    req.conn_flag |= GlobalSetting::UBS_ENABLE_DEGRADE ? URMA_SOCKET_MASK_DEGRADE : 0;
    req.conn_flag |= GlobalSetting::UBS_BACKUP_LINK_ENABLED ? URMA_SOCKET_MASK_LINK_SWITCH : 0;
    req.path_cooling_mask = UrmaJettyPathPool::CooledMask(urma_sock->DstIp());
    UrmaJettyPathPool::LogPathCoolingHandshake(new_fd, urma_sock->DstIp(), req.path_cooling_mask);

    auto context_pool = UrmaBackend::Instance().GetContextPoll();
    req.client_physical_cpu_id = context_pool->PhysicalCpuId();
    /* Keep the legacy enumeration on wire; port health is superseded by path_cooling_mask. */
    auto sorted_contexts = context_pool->SortedContexts();
    req.context_count = std::min(static_cast<uint32_t>(sorted_contexts.size()), URMA_MAX_CONTEXT_COUNT);
    for (uint32_t i = 0; i < req.context_count; ++i) {
        const auto &ctx = sorted_contexts[i];
        req.context_health[i].eid_index = ctx->EidInfo().eid_index;
        req.context_health[i].is_bad = 0;
    }

    /* carry last broken conn_id for this peer so server can clean stale resources */
    uint64_t peer_addr_id = urma_sock->GetPeerAddrId();
    req.last_conn_id = UrmaBackend::Instance().TakeBrokenConnId(peer_addr_id);

    Result ret = SocketConnHelper::SendLengthPrefixed(raw_fd_, &req, sizeof(req), NEGOTIATE_REPLY_TIMEOUT_MS);
    if (ret != UBS_OK) {
        UBS_VLOG_ERR("negotiate fd=%d, send length prefixed for req(%zu: ver=%u) buff_size_kb(%u, %u) failed: %d",
                     new_fd, sizeof(req), req.peer_version, req.send_buf_kb, req.recv_buf_kb, ret);
        return ret;
    }

    UrmaNegotiateRsp rsp = {};
    ret = SocketConnHelper::RecvLengthPrefixed(raw_fd_, &rsp, sizeof(rsp), NEGOTIATE_REPLY_TIMEOUT_MS);
    if (ret != UBS_OK) {
        UBS_VLOG_ERR("negotiate fd=%d, recv rsp of size=%zu failed: %d", raw_fd_, sizeof(rsp), ret);
        return ret;
    }

    if (rsp.ret_code != 0) {
        UBS_VLOG_WARN("negotiate fd=%d, recv rsp ret_code=%d, buf_size mismatch, fail", raw_fd_, rsp.ret_code);
        return UBS_UB_ACCEPT;
    }

    uint32_t negotiated_version = rsp.negotiated_version;
    UBSVersion negotiated_ver(negotiated_version);
    VersionCheckResult ver_result = negotiated_ver.ValidateNegotiated(local_version);
    if (ver_result == VersionCheckResult::kMajorMismatch) {
        UBS_VLOG_ERR("negotiate fd=%d, version major mismatch (server version %u.%u.%u), degrade to TCP", raw_fd_,
                     negotiated_ver.major, negotiated_ver.minor, negotiated_ver.patch);
        return UBS_TCP_EXCHANGE | UBS_DEGRADABLE_MASK;
    }
    /* negotiate succeeded: drop the broken record for this peer */
    if (req.last_conn_id != 0) {
        UrmaBackend::Instance().EraseBrokenConn(peer_addr_id);
    }
    urma_sock->SetTransMode(rsp.trans_mode);
    urma_sock->SetSocketFlags(rsp.conn_flag);
    urma_sock->SetConnId(rsp.conn_id);
    int32_t local_active_index = -1;
    if (!context_pool->PathIndices(rsp.selected_path_id, &local_active_index, nullptr)) {
        UBS_VLOG_WARN("negotiate fd=%d, has no path valid: %d", raw_fd_, rsp.selected_path_id);
        return UBS_TCP_EXCHANGE | SocketMaskToErrnoFlag(urma_sock->socket_flags);
    }
    urma_sock->context_ = context_pool->ContextByActiveIndex(local_active_index);
    if (urma_sock->context_ == nullptr) {
        UBS_VLOG_WARN("negotiate fd=%d, path=%d has no local context at active=%d", raw_fd_, rsp.selected_path_id,
                      local_active_index);
        return UBS_TCP_EXCHANGE | SocketMaskToErrnoFlag(urma_sock->socket_flags);
    }
    urma_sock->SetPathInfo(rsp.selected_path_id, local_active_index);
    char path_text[URMA_PATH_TEXT_SIZE];
    UrmaJettyPathPool::FormatPath(rsp.selected_path_id, path_text, sizeof(path_text));
    UBS_VLOG_DEBUG("path applied: role=client fd=%d conn_id=%lu %s eid=" EID_FMT, raw_fd_,
                   static_cast<unsigned long>(rsp.conn_id), path_text, EID_ARGS(urma_sock->context_->EidInfo().eid));
    return UBS_OK;
}

Result UrmaConnectorOps::CreateSocketResources(SocketPtr &sock)
{
    UrmaSocket *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
    if (urma_sock == nullptr) {
        UBS_VLOG_ERR("CreateSocketResources fd=%d, socket not urma-socket.");
        return UBS_INVALID_PARAM;
    }

    /* 根据协商后的 buf_size 初始化 send/recv ring buffer（两端已校验一致，等于 UBS_CONNECTS_BUF_DEFAULT_KB） */
    Result buf_ret = urma_sock->InitBufs(UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB);
    if (UNLIKELY(buf_ret != UBS_OK)) {
        UBS_VLOG_ERR("CreateSocketResources InitBufs failed, fd=%d, ret=%d", urma_sock->Fd(), buf_ret);
        return buf_ret;
    }

    auto res = urma_sock->GenerateSocketCommOps(sock);
    if (UNLIKELY(res != UBS_OK)) {
        UBS_VLOG_ERR("GenerateSocketCommOps failed: %d", res);
        return res;
    }

    return urma_sock->ExchangeSocketResources();
}

void UrmaConnectorOps::DestroySocketResources() {}

} // namespace urma
} // namespace ubs
} // namespace ock
