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
#include "urma_conn_ops.h"

#include <sys/eventfd.h>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_version.h"
#include "core/ubsocket_socket.h"
#include "core/ubsocket_socket_helper.h"
#include "under_api/dl_libc_api.h"
#include "urma_jetty_path_pool.h"
#include "urma_setting.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {

uint32_t NegotiateServerConnFlag(uint32_t peer_flag)
{
    uint32_t ret_flag = 0;
    if (GlobalSetting::UBS_ENABLE_DEGRADE) {
        ret_flag |= (peer_flag & URMA_SOCKET_MASK_DEGRADE);
    }
    if (GlobalSetting::UBS_BACKUP_LINK_ENABLED) {
        ret_flag |= (peer_flag & URMA_SOCKET_MASK_LINK_SWITCH);
    }
    return ret_flag;
}

} // namespace

UrmaConnOps::UrmaConnOps(ConnRole role, int fd, const SocketPtr &sock, const ConnectorOpsPtr &connector_ops,
                         const struct sockaddr &addr, socklen_t addr_len)
    : UBConnOpsBase(role, fd, addr, addr_len),
      sock_(sock),
      connector_ops_(connector_ops)
{
    if (sock_ != nullptr) {
        sock_->SetPeerAddrId(SocketConnHelper::PackSockAddrToId(&addr_));
    }
    if (role == ConnRole::kClient) {
        urma_sock_ = RefStaticCastToRaw<UrmaSocket>(sock);
        lp_reader_.Begin(&rsp_, sizeof(rsp_));
    } else {
        was_blocking_ = SocketConnHelper::IsBlocking(fd);
        lp_reader_.Begin(&req_, sizeof(req_));
    }
}

/* ==================== 交换骨架 ==================== */

ConnFlushOutcome UrmaConnOps::FlushStaged()
{
    if (pending_send_buf_.empty()) {
        return ConnFlushOutcome::kOk;
    }
    Result ret = FlushPendingSend();
    if (ret == UBS_WOULD_BLOCK) {
        return ConnFlushOutcome::kPending;
    }
    return (ret == UBS_OK) ? ConnFlushOutcome::kOk : ConnFlushOutcome::kFailed;
}

int UrmaConnOps::RecvFixedRaw(void *dst, size_t size)
{
    ssize_t n = buf_.Advance(fd_, size);
    if (n < 0) {
        return -1;
    }
    if (!buf_.Ready(size)) {
        return 0;
    }
    memcpy(dst, buf_.Data(), size);
    buf_.Reset();
    return 1;
}

/* Server + TFO：同步路径在协商前由 AcceptorOps::ValidateProtocol 消费 SYN 前导 magic(8B)，
 * reactor 路径无该调用点；若不消费，magic 前 4 字节（"TPDA" = 0x41445054）会被
 * LengthPrefixedReader 误当 body_len 触发丢弃上限，建链必然失败。
 * 因此这里按同一 wire 布局 [magic 8B][4B body_len][body] 先非阻塞消费并校验前导，再进入帧解析。 */
TfoPreambleOutcome UrmaConnOps::RecvTfoPreamble()
{
    /* 非 TFO 模式：URMA 控制面无前导（对齐 UrmaAcceptorOps::ValidateProtocol 的非 TFO 空实现） */
    if (GlobalSetting::UBS_HAND_SHAKE_MODE != UBHandshakeMode::TFO) {
        tfo_preamble_done_ = true;
        return TfoPreambleOutcome::kOk;
    }

    /* Advance 只累积到 expected，不会多读 body；对端关闭/recv 出错返回 kFailed */
    if (buf_.Advance(fd_, sizeof(uint64_t)) < 0) {
        UBS_SLOG_WARN("UrmaConnOps failed to receive the TFO control-plane preamble, so negotiate cannot start and "
                      "setup will abort; check peer protocol and socket readability. ( "
                      << "errno=" << errno << ", local_fd=" << fd_ << " )");
        return TfoPreambleOutcome::kFailed;
    }
    if (!buf_.Ready(sizeof(uint64_t))) {
        return TfoPreambleOutcome::kPending; /* 前导未收全：保持监听，可读后重入续读 */
    }

    uint64_t magic = 0;
    memcpy(&magic, buf_.Data(), sizeof(magic));
    buf_.Reset();
    if (magic != CONTROL_PLANE_PROTOCOL_NEGOTIATION) {
        UBS_SLOG_ERR("UrmaConnOps TFO preamble magic did not match the URMA control-plane marker, so handshake fails "
                     "and the connection will close without degradation. ( "
                     << "magic=0x" << std::hex << magic << std::dec << ", local_fd=" << fd_ << " )");
        return TfoPreambleOutcome::kFailed;
    }
    tfo_preamble_done_ = true;
    return TfoPreambleOutcome::kOk;
}

/* ==================== 角色钩子 ==================== */

Result UrmaConnOps::PrepareSocket()
{
    if (role_ == ConnRole::kServer) {
        if (!EnsureSocketCreated()) {
            return UBS_ERROR;
        }
        ApplyNegotiatedConfig();
        return UBS_OK;
    }

    Result ret = SocketBase::GenerateSocketCommOps(sock_);
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("UrmaConnOps failed to generate socket comm ops during client prepare, so URMA resource setup "
                     "cannot proceed and connection establishment aborts. ( "
                     << "ret=" << ret << ", local_fd=" << fd_ << " )");
    }
    return ret;
}

Result UrmaConnOps::BeforeImportPeer()
{
    if (role_ == ConnRole::kServer) {
        return RegisterSocket();
    }
    return UBS_OK;
}

void UrmaConnOps::OnConnEstablished()
{
    if (role_ != ConnRole::kServer) {
        return;
    }
    if (sock_ != nullptr) {
        sock_->State(SOCK_STAT_ESTABLISHED);
        sock_->RecordConnectionStats(false);
        auto *sockBase = RefStaticCastToRaw<SocketBase>(sock_);
        if (sockBase != nullptr) {
            sockBase->ReleaseConnObjects();
        }
    }
    if (urma_sock_ != nullptr) {
        UBS_SLOG_DEBUG("Server URMA connection established, so the accept path can hand the fd to the application. ( "
                       << urma_sock_->LogInfo() << " )");
    }
    if (was_blocking_) {
        SocketConnHelper::SetBlocking(fd_);
    }
}

/* ==================== Client 降级与收尾 ==================== */

void UrmaConnOps::MarkFailure(int err_no, bool degradable)
{
    SetFailureErrno(err_no);
    degradable_ = degradable;
}

uint64_t UrmaConnOps::IdleTimeoutMs() const
{
    /* client 等 NegotiateRsp 阶段对齐同步路径预算（NEGOTIATE_REPLY_TIMEOUT_MS=2s，见同步
     * UrmaConnectorOps::Negotiate 收 rsp 预算）；其余阶段（含 server 等 req、双方资源交换）
     * 沿用全局宽松空闲超时：重活内联在共享 poll 线程，收紧会误杀仍在合法交换窗口内的连接 */
    if (role_ == ConnRole::kClient && State() == ConnState::kWaitNegotiate) {
        return NEGOTIATE_REPLY_TIMEOUT_MS;
    }
    return CONN_IDLE_TIMEOUT_MS;
}

bool UrmaConnOps::DegradeToTcp(SocketCreateType create_type)
{
    SocketPtr raw;
    Result ret = SocketBase::Create(fd_, SocketProtocol::TCP, raw);
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("UrmaConnOps failed to wrap the fd as a raw TCP socket during degradation, so in-band URMA-to-TCP "
                     "fallback cannot complete and setup fails. ( "
                     << "ret=" << ret << ", local_fd=" << fd_ << " )");
        return false;
    }
    raw->create_type_ = create_type;
    /*
     * fd 号可能已被内核复用并映射到新连接: 只有槽位仍是本连接可替换的对象时才替换,
     * 否则会把新连接的注册项挤掉(旧对象被释放, 新 fd 语义错乱)。
     *
     * Server 在 negotiate 阶段可能尚未 RegisterSocket(注册点在 BeforeImportPeer):
     * 此时槽位仍是 accept 放入的 TCP 占位(或空), 与 RegisterSocket 的可替换条件一致。
     */
    const Socket *expected = sock_.Get();
    SocketPtr current;
    if (!registered_.load(std::memory_order_acquire)) {
        current = ArraySet<Socket>::GetInstance().GetItem(fd_);
        if (current.Get() != nullptr && current.Get() != sock_.Get() &&
            current->Type() != SocketProtocol::TCP) {
            UBS_SLOG_WARN("UrmaConnOps skipped URMA-to-TCP degradation because this connection no longer owns the fd "
                          "slot, so fallback cannot be applied safely. ( "
                          << "local_fd=" << fd_ << " )");
            return false;
        }
        expected = current.Get();
    }
    if (!ArraySet<Socket>::GetInstance().OverrideItemIf(fd_, expected, raw.Get())) {
        UBS_SLOG_WARN("UrmaConnOps skipped URMA-to-TCP degradation because this connection no longer owns the fd slot, "
                      "so fallback cannot be applied safely. ( "
                      << "local_fd=" << fd_ << " )");
        return false;
    }
    if (sock_ != nullptr) {
        UBS_SLOG_INFO("UBSocket degraded this connection to TCP after the URMA path failed, so traffic continues over "
                      "TCP; check negotiate/version/path logs if URMA was expected. ( "
                      << sock_->LogInfo() << " )");
    } else {
        /* sock_ not created yet (server no-path / mismatch before EnsureSocketCreated); peer from accept addr_. */
        UBS_SLOG_INFO("UBSocket degraded this connection to TCP after the URMA path failed, so traffic continues over "
                      "TCP; check negotiate/version/path logs if URMA was expected. ( "
                      << "local_fd=" << fd_ << ", peer="
                      << SocketConnHelper::ExtractIpFromSockAddr(&addr_) << ":"
                      << SocketConnHelper::ExtractPortFromSockAddr(&addr_) << " )");
    }
    return true;
}

ConnStageResult UrmaConnOps::ServerDegradeToTcp()
{
    if (!degradable_) {
        return ConnStageResult::kFailed;
    }
    if (!DegradeToTcp(SOCK_CREATE_TYPE_ACCEPT)) {
        UBS_SLOG_ERR("UrmaConnOps failed to degrade to TCP on the server import/ack failure path, so the accept "
                     "path cannot deliver a TCP fallback fd. ( "
                     << "local_fd=" << fd_ << ", peer="
                     << SocketConnHelper::ExtractIpFromSockAddr(&addr_) << ":"
                     << SocketConnHelper::ExtractPortFromSockAddr(&addr_) << " )");
        return ConnStageResult::kFailed;
    }
    state_.store(ConnState::kConnEstablished, std::memory_order_release);
    if (sock_ != nullptr) {
        OnConnCleanup();
    }
    if (was_blocking_) {
        SocketConnHelper::SetBlocking(fd_);
    }
    return ConnStageResult::kDone;
}

void UrmaConnOps::OnConnDone()
{
    if (role_ != ConnRole::kClient) {
        return; /* Server ESTABLISHED/blocking finalization is inline in DoWaitPeerAck or the degrade branch */
    }
    if (sock_ == nullptr) {
        return;
    }
    auto *sockBase = RefStaticCastToRaw<SocketBase>(sock_);
    if (sockBase == nullptr) {
        return;
    }

    sockBase->connect_error_.store(0, std::memory_order_release);

    if (connector_ops_ != nullptr) {
        connector_ops_->conn_info.type_fd = 1;
    }
    sock_->create_type_ = SOCK_CREATE_TYPE_CONNECT;
    /* 连接已就绪可写：先置 writable_ready_，延迟注册时据此补投 EPOLLOUT（应用尚未 ADD 则维持该标志） */
    sockBase->SetWritableReady(true);
    sockBase->SetAsyncConnectState(SOCK_STAT_ESTABLISHED);
    sock_->RecordConnectionStats(true);
    sockBase->RegisterPendingEpollAdd();
    /* connect finished: release the deferred-registration object and acceptor_/connector_ that are
     * only used during connect */
    sockBase->ReleaseConnObjects();
}

void UrmaConnOps::OnConnFailed()
{
    if (role_ == ConnRole::kClient) {
        ClientOnConnFailed();
        return;
    }
    ServerOnConnFailed();
}

void UrmaConnOps::ClientOnConnFailed()
{
    if (sock_ == nullptr) {
        return;
    }
    auto *sockBase = RefStaticCastToRaw<SocketBase>(sock_);
    if (sockBase == nullptr) {
        return;
    }

    if (degradable_ && DegradeToTcp()) {
        sockBase->connect_error_.store(0, std::memory_order_release);
        sockBase->SetWritableReady(true);
        sockBase->SetAsyncConnectState(SOCK_STAT_CLOSE);
        sockBase->RegisterPendingEpollAdd();
        return;
    }

    OnConnCleanup();
    int err = FailureErrno();
    if (err == 0) {
        err = ECONNREFUSED;
    }
    sockBase->connect_error_.store(err, std::memory_order_release);
    sockBase->SetAsyncConnectState(SOCK_STAT_CLOSE);
    SocketConnHelper::LogClientConnectFailure(fd_, &addr_, addr_len_, err);
    sockBase->NotifyConnectFailed();
}

void UrmaConnOps::ServerOnConnFailed()
{
    bool expected = true;
    if (registered_.compare_exchange_strong(expected, false)) {
        /* 只摘除本连接的注册项: fd 被复用后槽位可能已属于新连接, 不能误删(会释放新对象) */
        if (sock_ == nullptr || !ArraySet<Socket>::GetInstance().OverrideItemIf(fd_, sock_.Get(), nullptr)) {
            UBS_SLOG_WARN("UrmaConnOps skipped server ArraySet cleanup because this connection no longer owns the fd "
                          "slot, so the mapping was left unchanged to protect a newer connection. ( "
                          << "local_fd=" << fd_ << " )");
        }
    }
}

void UrmaConnOps::CleanStaleSock(uint64_t stale_conn_id)
{
    /* 对齐同步路径：遍历 ArraySet，清理同 conn_id 的陈旧 URMA accept 连接（本连接尚未注册，无自清理风险） */
    ArraySet<Socket>::GetInstance().ForEach([&](int stale_fd, Socket *stale_sock) {
        if (stale_sock == nullptr || stale_sock->Type() != SocketProtocol::URMA ||
            stale_sock->create_type_ != SOCK_CREATE_TYPE_ACCEPT || stale_fd == fd_) {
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
        UBS_VLOG_TRACE("UrmaConnOps negotiate fd=%d, stale conn_id=%lu cleaned, stale fd=%d", fd_,
                       (unsigned long)stale_conn_id, stale_fd);
    });
}

void UrmaConnOps::OnConnCleanup()
{
    if (peer_imported_) {
        peer_imported_ = false;
    }
    if (urma_sock_ != nullptr) {
        urma_sock_->DestroyUrmaResources();
    }
}

/* ==================== 协商帧 ==================== */

Result UrmaConnOps::BuildNegotiateReq()
{
    if (!pending_send_buf_.empty()) {
        return UBS_OK; /* 已构建，等待 poll 线程续发 */
    }
    if (urma_sock_ == nullptr) {
        UBS_SLOG_ERR("UrmaConnOps cannot build the negotiate request because the URMA socket object is missing, so "
                     "client handshake aborts before sending. ( "
                     << "local_fd=" << fd_ << " )");
        return UBS_ERROR;
    }

    UBSVersion local_version = UBS_PROTOCOL_VERSION;
    UrmaNegotiateReq req = {};
    req.peer_version = local_version.GetWhole();
    req.trans_mode = UrmaSetting::UBS_TRANS_MODE;
    req.send_buf_kb = UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB;
    req.recv_buf_kb = UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB;
    req.conn_flag |= GlobalSetting::UBS_ENABLE_DEGRADE ? URMA_SOCKET_MASK_DEGRADE : 0;
    req.conn_flag |= GlobalSetting::UBS_BACKUP_LINK_ENABLED ? URMA_SOCKET_MASK_LINK_SWITCH : 0;
    req.path_cooling_mask = UrmaJettyPathPool::CooledMask(urma_sock_->DstIp());
    UrmaJettyPathPool::LogPathCoolingHandshake(fd_, urma_sock_->DstIp(), req.path_cooling_mask);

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

    /* 携带对端上次坏链的 conn_id，server 据此清理陈旧连接 */
    sent_last_conn_id_ = UrmaBackend::Instance().TakeBrokenConnId(urma_sock_->GetPeerAddrId());
    req.last_conn_id = sent_last_conn_id_;
    req.super_pod_id = context_pool->SuperPodId();

    uint32_t body_len = sizeof(req);
    pending_send_buf_.resize(sizeof(uint32_t) + sizeof(req));
    memcpy(pending_send_buf_.data(), &body_len, sizeof(body_len));
    memcpy(pending_send_buf_.data() + sizeof(body_len), &req, sizeof(req));
    pending_send_off_ = 0;
    wants_writable_ = false;
    return UBS_OK;
}

Result UrmaConnOps::BuildNegotiateReply()
{
    if (!pending_send_buf_.empty()) {
        return UBS_OK; /* 已构建，等待 poll 线程续发 */
    }

    UBSVersion local_version = UBS_PROTOCOL_VERSION;
    UBSVersion peer_version(req_.peer_version);
    UBSVersion negotiated;
    VersionCheckResult ver_result = local_version.Negotiate(peer_version, negotiated);
    if (ver_result == VersionCheckResult::kMajorMismatch) {
        UBS_SLOG_WARN("UrmaConnOps server negotiate detected a major protocol version mismatch with the peer, so a "
                      "mismatch reply will be sent and the accept path may degrade to TCP. ( "
                      << "peer_major=" << peer_version.major << ", local_major=" << local_version.major
                      << ", local_fd=" << fd_ << " )");
        /* 版本 major 不匹配：negotiated_version 发本端版本号，供对端 ValidateNegotiated 判定降级；
         * rsp 照常经 FlushStaged 发出，降级决策由 DoWaitNegotiate 依据 negotiate_mismatch_ 执行 */
        UrmaNegotiateRsp rsp = {};
        rsp.negotiated_version = local_version.GetWhole();
        rsp.selected_context_index = -1; /* mismatch 通知不携带 context，对齐正常路径 -1 表示无 context 的约定 */
        uint32_t body_len = sizeof(rsp);
        pending_send_buf_.resize(sizeof(uint32_t) + sizeof(rsp));
        memcpy(pending_send_buf_.data(), &body_len, sizeof(body_len));
        memcpy(pending_send_buf_.data() + sizeof(body_len), &rsp, sizeof(rsp));
        pending_send_off_ = 0;
        wants_writable_ = false;
        negotiate_mismatch_ = true;
        return UBS_OK;
    }

    auto contextPool = UrmaBackend::Instance().GetContextPoll();
    const uint32_t localSuperPodId = contextPool == nullptr ? 0 : contextPool->SuperPodId();
    if (req_.super_pod_id != localSuperPodId) {
        UBS_SLOG_WARN("UrmaConnOps server negotiate detected a SuperPod ID mismatch. ( "
                      << "peer_super_pod_id=" << req_.super_pod_id << ", local_super_pod_id=" << localSuperPodId
                      << ", local_fd=" << fd_ << " )");
        UrmaNegotiateRsp rsp = {};
        rsp.ret_code = URMA_NEGOTIATE_SUPER_POD_MISMATCH;
        rsp.negotiated_version = local_version.GetWhole();
        rsp.selected_context_index = -1; /* mismatch 通知不携带 context，对齐正常路径 -1 表示无 context 的约定 */
        uint32_t body_len = sizeof(rsp);
        pending_send_buf_.resize(sizeof(uint32_t) + sizeof(rsp));
        memcpy(pending_send_buf_.data(), &body_len, sizeof(body_len));
        memcpy(pending_send_buf_.data() + sizeof(body_len), &rsp, sizeof(rsp));
        pending_send_off_ = 0;
        wants_writable_ = false;
        negotiate_mismatch_ = true;
        return UBS_OK;
    }

    /* 协商结果先缓存到本状态机：socket 对象由共享 executor 创建后再写回（见 ApplyNegotiatedConfig） */
    negotiated_version_ = negotiated.GetWhole();
    peer_version_ = peer_version.GetWhole();
    trans_mode_ = std::min(req_.trans_mode, UrmaSetting::UBS_TRANS_MODE);
    conn_flag_ = NegotiateServerConnFlag(req_.conn_flag);

    /* 对端上次坏链遗留的陈旧连接先清理，并分配本连接号（同步/异步共用全局分配器） */
    if (req_.last_conn_id != 0) {
        CleanStaleSock(req_.last_conn_id);
    }
    conn_id_ = UrmaBackend::Instance().AllocConnId();

    selected_context_ = contextPool->SelectPath(req_.path_cooling_mask, req_.client_physical_cpu_id, &selected_path_id_,
                                                &local_active_index_);

    uint32_t local_kb = UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB;
    if (req_.send_buf_kb != local_kb || req_.recv_buf_kb != local_kb) {
        UBS_SLOG_WARN("UrmaConnOps server negotiate rejected mismatched buffer sizes, so the handshake fails and the "
                      "peer will see connection refused; align UBS_CONNECTS_BUF settings on both ends. ( "
                      << "peer_send_kb=" << req_.send_buf_kb << ", peer_recv_kb=" << req_.recv_buf_kb
                      << ", local_kb=" << local_kb << ", local_fd=" << fd_ << " )");
        MarkFailure(ECONNREFUSED, false);
        return UBS_ERROR;
    }
    conn_buf_kb_ = local_kb;

    UrmaNegotiateRsp rsp = {};
    rsp.ret_code = 0;
    rsp.negotiated_version = negotiated_version_;
    rsp.trans_mode = trans_mode_;
    rsp.send_buf_kb = conn_buf_kb_;
    rsp.recv_buf_kb = conn_buf_kb_;
    rsp.conn_flag = conn_flag_;
    rsp.selected_context_index = -1; /* deprecated */
    rsp.selected_path_id = selected_path_id_;
    rsp.conn_id = conn_id_;

    uint32_t body_len = sizeof(rsp);
    pending_send_buf_.resize(sizeof(uint32_t) + sizeof(rsp));
    memcpy(pending_send_buf_.data(), &body_len, sizeof(body_len));
    memcpy(pending_send_buf_.data() + sizeof(body_len), &rsp, sizeof(rsp));
    pending_send_off_ = 0;
    wants_writable_ = false;
    return UBS_OK;
}

void UrmaConnOps::ApplyNegotiatedConfig()
{
    /* 协商结果已由各自分支缓存到统一字段（client 来自 rsp_，server 来自 req_/协商结果）；仅 peer 版本为 server 专有 */
    urma_sock_->SetTransMode(trans_mode_);
    urma_sock_->SetSocketFlags(conn_flag_); /* wire 上的 conn_flag 已是 URMA_SOCKET_MASK 域 */
    urma_sock_->SetConnId(conn_id_);
    if (selected_context_ != nullptr) {
        urma_sock_->context_ = selected_context_; /* friend 访问，与同步路径一致 */
        urma_sock_->SetPathInfo(selected_path_id_, local_active_index_);
        char path_text[URMA_PATH_TEXT_SIZE];
        UrmaJettyPathPool::FormatPath(selected_path_id_, path_text, sizeof(path_text));
        UBS_VLOG_DEBUG("path applied: role=%s fd=%d conn_id=%lu %s eid=" EID_FMT,
                       role_ == ConnRole::kClient ? "client" : "server", fd_, static_cast<unsigned long>(conn_id_),
                       path_text, EID_ARGS(selected_context_->EidInfo().eid));
    }
    /* 根据协商后的 buf_size 初始化 send/recv ring buffer */
    if (urma_sock_->InitBufs(conn_buf_kb_) != UBS_OK) {
        UBS_SLOG_ERR("UrmaConnOps failed to initialize negotiated ring buffers, so URMA data paths cannot be used on "
                     "this connection; check buffer sizing and memory pressure. ( "
                     << "buf_kb=" << conn_buf_kb_ << ", local_fd=" << fd_ << " )");
    }
}

/* ==================== 资源创建/导入 ==================== */

Result UrmaConnOps::CreateResourcesAndStageLocal()
{
    if (urma_sock_ == nullptr && role_ == ConnRole::kClient) {
        UBS_SLOG_ERR("UrmaConnOps cannot create URMA resources because the URMA socket object is missing, so resource "
                     "exchange aborts. ( "
                     << "local_fd=" << fd_ << " )");
        return UBS_ERROR;
    }

    Result ret = PrepareSocket(); /* Client: GenerateSocketCommOps；Server: EnsureSocketCreated + ApplyConfig */
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("UrmaConnOps prepare socket failed before URMA resource creation, so staged local segments "
                     "cannot be built and setup aborts. ( "
                     << "ret=" << ret << ", local_fd=" << fd_ << " )");
        return ret;
    }
    if (urma_sock_ == nullptr) {
        UBS_SLOG_ERR("UrmaConnOps cannot create URMA resources because the URMA socket object is missing, so resource "
                     "exchange aborts. ( "
                     << "local_fd=" << fd_ << " )");
        return UBS_ERROR;
    }
    ret = urma_sock_->CreateUrmaResources();
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("UrmaConnOps CreateUrmaResources failed, so jetty and segment setup aborts and the connection "
                     "cannot complete unless degradation is allowed. ( "
                     << "ret=" << ret << ", local_fd=" << fd_ << " )");
        return ret;
    }
    ret = urma_sock_->BuildLocalSegExInfo(local_seg_ex_);
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("UrmaConnOps failed to build local segment export info for the peer, so resource exchange cannot "
                     "continue and setup aborts. ( "
                     << "ret=" << ret << ", local_fd=" << fd_ << " )");
        return ret;
    }
    /* 不在重活内发送：暂存 local seg，交由后续 Execute 非阻塞续发；置 wants_writable_ 让 reactor 追加 POLLOUT */
    StageControl(&local_seg_ex_, sizeof(local_seg_ex_));
    return UBS_OK;
}

Result UrmaConnOps::ImportPeerAndStageAck()
{
    if (urma_sock_ == nullptr) {
        return UBS_ERROR;
    }
    /* Server 侧 ArraySet 注册已由 BeforeImportPeer 内联完成；防御性校验，保证投空 recv WR 前 socket 已可见 */
    if (role_ == ConnRole::kServer && !registered_.load(std::memory_order_acquire)) {
        UBS_SLOG_ERR("UrmaConnOps attempted to import peer segments before the socket was registered, so setup aborts "
                     "to avoid inconsistent ArraySet state. ( "
                     << "local_fd=" << fd_ << " )");
        return UBS_ERROR;
    }

    Result ret = urma_sock_->ImportPeerSegments(peer_seg_ex_);
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("UrmaConnOps ImportPeerSegments failed, so remote memory cannot be bound and the connection "
                     "exchange aborts. ( "
                     << "ret=" << ret << ", local_fd=" << fd_ << " )");
        return ret;
    }
    /* Bind peer seg info should execute before ack ret */
    urma_sock_->BindPeerInfo(peer_seg_ex_.ex);
    peer_imported_.store(true, std::memory_order_release);

    /* 不在重活内发送：暂存 ack，交由后续 Execute 非阻塞续发；置 wants_writable_ 让 reactor 追加 POLLOUT */
    Result ack_ret = UBS_OK;
    StageControl(&ack_ret, sizeof(ack_ret));
    return UBS_OK;
}

bool UrmaConnOps::EnsureSocketCreated()
{
    if (sock_ != nullptr) {
        return true;
    }

    int nb_ret = SocketConnHelper::SetNonBlocking(fd_);
    if (nb_ret != 0) {
        UBS_SLOG_ERR("UrmaConnOps failed to set the accepted fd non-blocking before creating the URMA socket, so async "
                     "handshake cannot proceed and setup aborts. ( "
                     << "errno=" << errno << ", local_fd=" << fd_ << " )");
        return false;
    }

    SocketPtr created;
    Result ret = SocketBase::Create(fd_, SocketProtocol::URMA, created);
    int event_fd = (ret == UBS_OK) ? eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC) : -1;
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("UrmaConnOps failed to create the URMA socket wrapper for this accepted fd, so negotiate cannot "
                     "continue on the URMA path. ( "
                     << "ret=" << ret << ", local_fd=" << fd_ << " )");
        return false;
    }

    if (event_fd < 0) {
        UBS_SLOG_ERR("UrmaConnOps eventfd() failed while creating the URMA socket, so readiness signaling cannot be "
                     "registered and setup aborts. ( "
                     << "errno=" << errno << ", errmsg=" << Func::Error2Str(errno) << ", local_fd=" << fd_ << " )");
        return false;
    }
    created->event_fd_ = event_fd;

    ret = SocketBase::GenerateSocketCommOps(created);
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("UrmaConnOps failed to generate socket comm ops for the accepted URMA socket, so async handshake "
                     "cannot continue and setup aborts. ( "
                     << "ret=" << ret << ", local_fd=" << fd_ << " )");
        return false; /* created 释放时 UnInitialize 会关闭 event_fd_ */
    }

    created->create_type_ = SOCK_CREATE_TYPE_ACCEPT;
    sock_ = created;
    urma_sock_ = RefStaticCastToRaw<UrmaSocket>(sock_);
    sock_->SetPeerAddrId(SocketConnHelper::PackSockAddrToId(&Addr()));
    UBS_SLOG_DEBUG("UrmaConnOps created the URMA socket object, so buffer init and jetty setup can continue. ( "
                   << urma_sock_->LogInfo() << " )");
    return true;
}

Result UrmaConnOps::RegisterSocket()
{
    if (registered_.load(std::memory_order_acquire)) {
        return UBS_OK;
    }
    if (sock_ == nullptr) {
        return UBS_ERROR;
    }
    bool expected = false;
    if (!registered_.compare_exchange_strong(expected, true)) {
        return UBS_OK; /* 其他路径已注册 */
    }
    /* fd 号可能已被内核复用: 槽位已属于另一条 UBS 连接时拒绝注册, 不能覆盖别人的对象;
     * 槽位为空或仍是 accept 时放入的 TCP RawSocket 占位时才允许替换。 */
    SocketPtr current = ArraySet<Socket>::GetInstance().GetItem(fd_);
    if (current.Get() != nullptr && current.Get() != sock_.Get() &&
        current->Type() != SocketProtocol::TCP) {
        registered_.store(false, std::memory_order_release);
        UBS_SLOG_ERR("UrmaConnOps refused to register the socket because the fd is already owned by another UBSocket, so "
                     "setup aborts to avoid corrupting the global fd map. ( "
                     << "local_fd=" << fd_ << " )");
        return UBS_ERROR;
    }
    if (!ArraySet<Socket>::GetInstance().OverrideItemIf(fd_, current.Get(), sock_.Get())) {
        registered_.store(false, std::memory_order_release);
        UBS_SLOG_ERR("UrmaConnOps register socket failed because the fd mapping changed concurrently, so setup aborts "
                     "without updating ArraySet. ( "
                     << "local_fd=" << fd_ << " )");
        return UBS_ERROR;
    }
    UBS_SLOG_DEBUG("UrmaConnOps registered the socket into ArraySet, so the fd maps to the URMA socket for later I/O. ( "
                   << urma_sock_->LogInfo() << " )");
    return UBS_OK;
}

/* ==================== 阶段 ==================== */

ConnStageResult UrmaConnOps::DoWaitTcpConnect()
{
    if (role_ != ConnRole::kClient) {
        return ConnStageResult::kFailed; /* Server 自 accept 起即已连接，不会进入本态 */
    }

    if (!tcp_connect_started_) {
        Result ret = connector_ops_->PrepareConnect(fd_, &addr_, addr_len_, sock_);
        if (ret != UBS_OK) {
            UBS_SLOG_WARN("UrmaConnOps PrepareConnect failed during the non-blocking TCP handshake, so URMA negotiate "
                          "never starts and connect fails. ( "
                          << "ret=" << ret << ", local_fd=" << fd_ << " )");
            MarkFailure(ECONNREFUSED, false);
            return ConnStageResult::kFailed;
        }
        tcp_connect_started_ = true;
        wants_writable_ = true; /* reactor 据此监听 POLLOUT，等非阻塞 TCP 握手完成 */
        return ConnStageResult::kPending;
    }

    /* POLLOUT 重入：TCP 握手结果由 SO_ERROR 判定 */
    int err = 0;
    socklen_t len = sizeof(err);
    if (LibcApi::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &err, &len) != 0) {
        int get_err = (errno != 0) ? errno : ECONNREFUSED;
        UBS_SLOG_WARN("UrmaConnOps could not read SO_ERROR after POLLOUT, so the TCP connect outcome is unknown and "
                      "setup fails conservatively. ( "
                      << "errno=" << get_err << ", local_fd=" << fd_ << " )");
        MarkFailure(get_err, false);
        return ConnStageResult::kFailed;
    }
    if (err != 0) {
        UBS_SLOG_WARN("UrmaConnOps TCP connect failed with a non-zero SO_ERROR, so URMA negotiate will not run and "
                      "connect fails. ( "
                      << "so_error=" << err << ", local_fd=" << fd_ << " )");
        MarkFailure(err, false);
        return ConnStageResult::kFailed;
    }

    SocketConnHelper::SetTcpNoDelay(fd_);

    /* 记录对端地址 id（坏链记录以 peer 地址为 key，对齐同步路径 Connector::Connect） */
    if (sock_ != nullptr) {
        sock_->SetPeerAddrId(SocketConnHelper::PackSockAddrToId(&addr_));
    }

    /* 对端非 UB（如 client UB + server TCP）时不做提前降级，继续走 Negotiate，与同步路径
     * Connector::Connect 保持一致：同步路径同样是协商失败而非直接降级（协商告吹的错误不含
     * UBS_DEGRADABLE_MASK，Connector::Connect 收敛为建链失败）。仅 server 协商回带 DEGRADE
     * 标志（如版本 mismatch、无健康 context）时才降级，与同步语义一致。 */
    if (BuildNegotiateReq() != UBS_OK) {
        MarkFailure(ECONNREFUSED, false);
        return ConnStageResult::kFailed;
    }
    wants_writable_ = true; /* 暂存 NegotiateReq，待 POLLOUT 续发 */
    state_.store(ConnState::kWaitNegotiate, std::memory_order_release);
    return ConnStageResult::kPending;
}

ConnStageResult UrmaConnOps::DoWaitNegotiate()
{
    const bool is_client = (role_ == ConnRole::kClient);

    /* 发起方先续发 NegotiateReq；接受方先收 NegotiateReq */
    if (is_client) {
        ConnFlushOutcome flush = FlushStaged();
        if (flush == ConnFlushOutcome::kPending) {
            return ConnStageResult::kPending; /* 保留 fd + POLLOUT，可写后重入续发 */
        }
        if (flush == ConnFlushOutcome::kFailed) {
            UBS_SLOG_WARN("UrmaConnOps failed to finish sending the negotiate request frame, so handshake aborts before "
                          "a server reply can be received. ( "
                          << "local_fd=" << fd_ << " )");
            MarkFailure(ECONNREFUSED, false);
            return ConnStageResult::kFailed;
        }
    }

    /* Server + TFO：先非阻塞消费并校验 SYN 前导 magic(8B)，再解析长度前缀帧（对齐同步路径
     * ProcessUBConnection -> ValidateProtocol 的消费顺序）；非 TFO 模式无前导，helper 内部直接放行 */
    if (role_ == ConnRole::kServer && !tfo_preamble_done_) {
        TfoPreambleOutcome preamble_outcome = RecvTfoPreamble();
        if (preamble_outcome == TfoPreambleOutcome::kPending) {
            return ConnStageResult::kPending; /* 前导未收全：保持监听，可读后重入续读 */
        }
        if (preamble_outcome == TfoPreambleOutcome::kFailed) {
            MarkFailure(ECONNREFUSED, false); /* 对齐同步路径 magic 校验失败即关闭，不降级 */
            return ConnStageResult::kFailed;
        }
    }

    if (!lp_reader_.Done()) {
        LpReadResult recv_ret = lp_reader_.Read(fd_, buf_, is_client ? "UrmaConnOps recv rsp" : "UrmaConnOps recv req");
        if (recv_ret != LpReadResult::kComplete) {
            if (recv_ret == LpReadResult::kPartial) {
                return ConnStageResult::kPending;
            }
            MarkFailure(ECONNREFUSED, false);
            return ConnStageResult::kFailed;
        }
    }
    if (IsAborted()) {
        return ConnStageResult::kFailed;
    }

    if (is_client) {
        if (rsp_.ret_code == URMA_NEGOTIATE_SUPER_POD_MISMATCH) {
            MarkFailure(ECONNREFUSED, true);
            return ConnStageResult::kFailed;
        }
        if (rsp_.ret_code != 0) {
            UBS_SLOG_WARN("UrmaConnOps client negotiate received a failing reply ret_code, so URMA setup aborts on this "
                          "connection. ( "
                          << "ret_code=" << rsp_.ret_code << ", local_fd=" << fd_ << " )");
            MarkFailure(ECONNREFUSED, false);
            return ConnStageResult::kFailed;
        }
        UBSVersion local_version = UBS_PROTOCOL_VERSION;
        UBSVersion negotiated_ver(rsp_.negotiated_version);
        if (negotiated_ver.ValidateNegotiated(local_version) == VersionCheckResult::kMajorMismatch) {
            /* 置 degradable_ 后由 ClientOnConnFailed 走 DegradeToTcp 带内降级 */
            UBS_SLOG_WARN("UrmaConnOps client negotiate detected a major version mismatch with the server, so this "
                          "connection will degrade to TCP if degradation is enabled. ( "
                          << "server_version=" << negotiated_ver.major << "." << negotiated_ver.minor << "."
                          << negotiated_ver.patch << ", local_fd=" << fd_ << " )");
            MarkFailure(ECONNREFUSED, true);
            return ConnStageResult::kFailed;
        }

        /* 协商成功：清除本端坏链记录 */
        if (sent_last_conn_id_ != 0) {
            UrmaBackend::Instance().EraseBrokenConn(urma_sock_->GetPeerAddrId());
            sent_last_conn_id_ = 0;
        }

        negotiated_version_ = rsp_.negotiated_version;
        trans_mode_ = rsp_.trans_mode;
        conn_flag_ = rsp_.conn_flag;
        conn_id_ = rsp_.conn_id;
        conn_buf_kb_ = rsp_.send_buf_kb;

        auto context_pool = UrmaBackend::Instance().GetContextPoll();
        selected_path_id_ = rsp_.selected_path_id;
        if (context_pool->PathIndices(selected_path_id_, &local_active_index_, nullptr)) {
            selected_context_ = context_pool->ContextByActiveIndex(local_active_index_);
        }
        if (selected_context_ == nullptr) {
            /* 无可用 path: 不能进入 ApplyNegotiatedConfig，否则 InitBufs 会解引用空 context_。
             * 此时 socket flags 尚未写回，直接按协商 conn_flag 判定可降级性（与 DegradeEnable 等价）。
             * 仍写回 conn_id，避免失败日志里 LogInfo 的 conn_id 一直为 0。 */
            urma_sock_->SetConnId(conn_id_);
            UBS_SLOG_WARN("UrmaConnOps client negotiate found no usable local URMA context for the selected path, so "
                          "setup fails and may degrade to TCP if allowed. ( "
                          << "selected_path_id=" << selected_path_id_ << ", " << urma_sock_->LogInfo() << " )");
            MarkFailure(ECONNREFUSED, (conn_flag_ & URMA_SOCKET_MASK_DEGRADE) != 0);
            return ConnStageResult::kFailed;
        }
        ApplyNegotiatedConfig();
    } else {
        Result build_ret = BuildNegotiateReply();
        if (build_ret != UBS_OK) {
            UBS_SLOG_WARN("UrmaConnOps BuildNegotiateReply failed, so the server cannot form a negotiate reply and "
                          "handshake aborts. ( "
                          << "ret=" << build_ret << ", local_fd=" << fd_ << " )");
            return ConnStageResult::kFailed;
        }
        ConnFlushOutcome flush = FlushStaged();
        if (flush == ConnFlushOutcome::kPending) {
            /* 非阻塞发送未发完：保留 fd 并由 reactor 追加 POLLOUT，可写后重入本函数续发（绝不阻塞 poll 线程） */
            return ConnStageResult::kPending;
        }
        if (flush == ConnFlushOutcome::kFailed) {
            UBS_SLOG_WARN("UrmaConnOps failed to finish sending the negotiate reply frame, so the client cannot "
                          "complete handshake and setup fails. ( "
                          << "local_fd=" << fd_ << " )");
            return ConnStageResult::kFailed;
        }
        /* mismatch rsp 已发回对端，本侧带内降级为 TCP；kDone 触发 done_cb，brpc 以普通 TCP 接受该 fd */
        if (negotiate_mismatch_) {
            if (!DegradeToTcp(SOCK_CREATE_TYPE_ACCEPT)) {
                UBS_SLOG_ERR("UrmaConnOps failed to degrade to TCP after sending a negotiate mismatch reply, so "
                             "the accept path cannot complete in-band fallback. ( "
                             << "local_fd=" << fd_ << " )");
                return ConnStageResult::kFailed;
            }
            state_.store(ConnState::kConnEstablished, std::memory_order_release);
            return ConnStageResult::kDone;
        }
        /* No usable path: the rsp carrying selected_path_id=0 has been sent; degrade in-band and
         * deliver (kDone), otherwise fail and close. */
        if (selected_context_ == nullptr) {
            /* Server peer identity is not on the socket yet (CaptureServerPeerAddrId runs later); use accept addr_. */
            UBS_SLOG_WARN("UrmaConnOps server negotiate found no usable jetty path after sending the reply, so URMA "
                          "cannot be used and in-band TCP degradation is required. ( "
                          << "local_fd=" << fd_ << ", peer="
                          << SocketConnHelper::ExtractIpFromSockAddr(&addr_) << ":"
                          << SocketConnHelper::ExtractPortFromSockAddr(&addr_) << " )");
            if (!DegradeToTcp(SOCK_CREATE_TYPE_ACCEPT)) {
                UBS_SLOG_ERR("UrmaConnOps failed to degrade to TCP after a no-valid-path negotiate reply, so the "
                             "accept path cannot deliver a TCP fallback fd. ( "
                             << "local_fd=" << fd_ << ", peer="
                             << SocketConnHelper::ExtractIpFromSockAddr(&addr_) << ":"
                             << SocketConnHelper::ExtractPortFromSockAddr(&addr_) << " )");
                return ConnStageResult::kFailed;
            }
            state_.store(ConnState::kConnEstablished, std::memory_order_release);
            return ConnStageResult::kDone;
        }
    }

    /* 内联重活：建 URMA 资源 + 组 local seg（暂存待发），不做阻塞 IO */
    Result create_ret = CreateResourcesAndStageLocal();
    if (create_ret != UBS_OK) {
        UBS_SLOG_WARN("UrmaConnOps CreateResourcesAndStageLocal failed, so local URMA resources and staged segments "
                      "cannot be prepared and setup fails or may degrade. ( "
                      << "ret=" << create_ret << ", local_fd=" << fd_ << " )");
        if (urma_sock_ == nullptr) {
            MarkFailure(ECONNREFUSED, IsDegradable(create_ret));
            return ConnStageResult::kFailed;
        }
        local_seg_ex_ = {};
        local_seg_ex_.ex.exchange_version = URMA_EXCHANGE_DEGRADE_SENTINEL;
        StageControl(&local_seg_ex_, sizeof(local_seg_ex_));
    }
    state_.store(ConnState::kWaitPeerRes, std::memory_order_release);
    return ConnStageResult::kPending; /* 下一阶段由后续 POLLOUT（续发 local seg）驱动 */
}

ConnStageResult UrmaConnOps::DoWaitPeerRes()
{
    if (IsAborted()) {
        return ConnStageResult::kFailed;
    }

    ConnFlushOutcome flush = FlushStaged();
    if (flush == ConnFlushOutcome::kPending) {
        return ConnStageResult::kPending;
    }
    if (flush == ConnFlushOutcome::kFailed) {
        UBS_SLOG_WARN("UrmaConnOps failed to finish sending the local segment export frame, so peer resource exchange "
                      "stalls and setup fails or may degrade. ( "
                      << "local_fd=" << fd_ << " )");
        MarkFailure(ECONNREFUSED, urma_sock_ != nullptr && urma_sock_->DegradeEnable());
        return ConnStageResult::kFailed;
    }

    int recv_ret = RecvFixedRaw(&peer_seg_ex_, sizeof(peer_seg_ex_));
    if (recv_ret == 0) {
        return ConnStageResult::kPending;
    }
    if (recv_ret < 0) {
        MarkFailure(ECONNREFUSED, urma_sock_ != nullptr && urma_sock_->DegradeEnable());
        return ConnStageResult::kFailed;
    }

    /* Server 先注册 ArraySet（先于 ImportPeerSegments，保证导入期间投空 recv WR 产生 WRITE_IMM 时可回查 socket） */
    Result hook_ret = BeforeImportPeer();
    if (hook_ret != UBS_OK) {
        UBS_SLOG_ERR("UrmaConnOps BeforeImportPeer register hook failed, so peer segments cannot be imported safely and "
                     "setup aborts. ( "
                     << "ret=" << hook_ret << ", local_fd=" << fd_ << " )");
        return ConnStageResult::kFailed;
    }

    /* 内联重活：导入对端段 + 组 ack（暂存待发），不做阻塞 IO */
    Result import_ret = ImportPeerAndStageAck();
    if (import_ret != UBS_OK) {
        UBS_SLOG_WARN("UrmaConnOps ImportPeerAndStageAck failed, so remote segments cannot be bound and setup fails or "
                      "may degrade. ( "
                      << "ret=" << import_ret << ", local_fd=" << fd_ << " )");
        /* Only record the request here: TCP may be delivered only after both ACKs are exchanged, so a timeout
         * in kWaitPeerAck must still report a connection failure to the caller. */
        MarkFailure(ECONNREFUSED, false);
        degrade_requested_ = IsDegradable(import_ret) || (urma_sock_ != nullptr && urma_sock_->DegradeEnable());
        /* Notify the peer and drain both ACKs before exposing a raw TCP socket to the application. */
        Result ack_ret = import_ret;
        if (degrade_requested_) {
            ack_ret |= UBS_DEGRADABLE_MASK;
        }
        StageControl(&ack_ret, sizeof(ack_ret));
        import_remote_failed_ = true;
        state_.store(ConnState::kWaitPeerAck, std::memory_order_release);
        return ConnStageResult::kPending;
    }
    state_.store(ConnState::kWaitPeerAck, std::memory_order_release);
    return ConnStageResult::kPending; /* 下一阶段由后续 POLLOUT（续发 ack）驱动 */
}

ConnStageResult UrmaConnOps::DoWaitPeerAck()
{
    if (IsAborted()) {
        return ConnStageResult::kFailed;
    }

    ConnFlushOutcome flush = FlushStaged();
    if (flush == ConnFlushOutcome::kPending) {
        return ConnStageResult::kPending;
    }
    if (flush == ConnFlushOutcome::kFailed) {
        UBS_SLOG_WARN("UrmaConnOps failed to finish sending the peer-import ack frame, so resource exchange cannot "
                      "complete and setup fails. ( "
                      << "local_fd=" << fd_ << " )");
        MarkFailure(ECONNREFUSED, false);
        return ConnStageResult::kFailed;
    }

    Result peer_ack = UBS_OK;
    int recv_ret = RecvFixedRaw(&peer_ack, sizeof(peer_ack));
    if (recv_ret == 0) {
        return ConnStageResult::kPending;
    }
    if (recv_ret < 0) {
        MarkFailure(ECONNREFUSED, false);
        return ConnStageResult::kFailed;
    }

    /* Both ACKs are consumed before degradation, so no control bytes leak into subsequent TCP data. */
    if (import_remote_failed_ || peer_ack != UBS_OK) {
        if (import_remote_failed_) {
            /* Both ACKs are now exchanged: only here may the requested degradation deliver TCP. */
            degradable_ = degrade_requested_;
        } else {
            MarkFailure(ECONNREFUSED, IsDegradable(peer_ack) && urma_sock_ != nullptr && urma_sock_->DegradeEnable());
        }
        if (role_ == ConnRole::kServer) {
            return ServerDegradeToTcp();
        }
        return ConnStageResult::kFailed;
    }

    if (role_ == ConnRole::kServer && urma_sock_ != nullptr) {
        urma_sock_->CaptureServerPeerAddrId();
    }
    if (UrmaBackend::Instance().DropTcpRetainFd(fd_) && urma_sock_ != nullptr) {
        urma_sock_->SetSocketFlags(URMA_SOCKET_MASK_TCP_DUPED);
    }

    if (urma_sock_ != nullptr) {
        urma_sock_->CommitRemotePeer(peer_seg_ex_); /* 内部含 SetSocketFlags(BIND_REMOTE) */
    }
    OnConnEstablished(); /* Server：State(ESTABLISHED) + 恢复 blocking；Client：no-op */
    state_.store(ConnState::kConnEstablished, std::memory_order_release);
    return ConnStageResult::kDone;
}

} // namespace urma
} // namespace ubs
} // namespace ock
