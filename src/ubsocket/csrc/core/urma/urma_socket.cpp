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

#include <arpa/inet.h>
#include <errno.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <new>
#include <utility>

#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_defines.h"
#include "core/ubsocket_socket_helper.h"
#include "jetty/urma_jetty_abstract.h"
#include "jetty/urma_jetty_pool_shared.h"
#include "jetty/urma_jetty_types.h"
#include "profiling/statistics/stat_data.h"
#include "tx_rx/urma_data_rx_ops.h"
#include "tx_rx/urma_data_tx_ops.h"
#include "under_api/dl_libc_api.h"
#include "under_api/urma/dl_urma_api.h"
#include "urma_backend.h"
#include "urma_inter_buf_pool.h"
#include "urma_resource_reaper.h"
#include "urma_setting.h"
#include "urma_socket.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {
/* Resolve the startup-fixed connection buffer mode. Only the initialization path may call this. */
ConnBufMode ResolveConnBufModeOnce() noexcept
{
    if (!UrmaSetting::UBS_CONN_SHARED_BUF_ENABLE || UrmaSetting::UBS_JETTY_POOL_MODE != JETTY_TYPE_SHARED) {
        return ConnBufMode::DEDICATED_CONN_BUF;
    }
    return ConnBufMode::SHARED_CONN_BUF;
}

void ReleaseAckHeadBlockRefs(void *ctx, UrmaMessageHead *head, bool releaseCredit) noexcept;
void ReleaseCloseHeadBlockRefs(void *ctx, UrmaMessageHead *head) noexcept;
} // namespace

void UrmaSocket::RecordConnectionStats(bool isClient) noexcept
{
    std::lock_guard<std::mutex> lock(ctrl_mutex_);
    if (!statistics_.CountConnection(isClient)) {
        const char *existingRole = statistics_.IsClient() ? "client" : "server";
        const char *requestedRole = isClient ? "client" : "server";
        UBS_SLOG_WARN("Duplicate connection stat publication was ignored so existing metadata is retained; review connection establishment for repeated publication. ( "
                      << LogInfo() << ", existing_role=" << existingRole << ", requested_role=" << requestedRole << " )");
        return;
    }
}

bool UrmaSocket::GetSocketStatInfo(StatDataEntry &row) const noexcept
{
    StatDataEntry sample{};
    urma_eid_t remoteEid{};
    bool hasLocalEid;
    bool hasRemoteEid;
    SocketState state;

    {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        if (!statistics_.IsConnectionRegistered()) {
            return false;
        }
        sample.conn_id = GetConnId();
        sample.metadata = sample.conn_id != 0 ? STAT_CONN : 0;
        sample.is_client = statistics_.IsClient();
        hasLocalEid = context_ != nullptr;
        if (hasLocalEid) {
            memcpy(sample.local_eid, &context_->EidInfo().eid, sizeof(sample.local_eid));
        }
        hasRemoteEid = jetty_ != nullptr && jetty_->GetRemoteEid(remoteEid);
        if (send_buf_ != nullptr) {
            const auto capacity = send_buf_->Capacity();
            const auto available = send_buf_->StatAvailable();
            if (available <= capacity) {
                sample.metadata |= STAT_RING;
                sample.ring_capacity = capacity;
                sample.ring_available = available;
            }
        }
        state = State();
    }

    sample.socket_id = Fd();
    const auto peerIp = GetStatPeerIp();
    if (!peerIp.empty()) {
        memcpy(sample.remote_ip, peerIp.c_str(), peerIp.size() + 1);
        sample.metadata |= STAT_IP;
    }
    if (hasLocalEid) {
        sample.metadata |= STAT_LOCAL_EID;
    }
    if (hasRemoteEid) {
        memcpy(sample.remote_eid, &remoteEid, sizeof(sample.remote_eid));
        sample.metadata |= STAT_REMOTE_EID;
    }
    sample.close_directions = (IsReadShutdown() ? STAT_RD : 0) | (IsWriteShutdown() ? STAT_WR : 0);
    const auto peer = peer_close_.load(std::memory_order_acquire);
    if (peer == PeerCloseState::RESET) {
        sample.close_directions |= STAT_PEER_RESET;
    } else if (peer == PeerCloseState::CLOSED) {
        sample.close_directions |= STAT_PEER_CLOSED;
    } else if (peer == PeerCloseState::SHUT_WR) {
        sample.close_directions |= STAT_PEER_WR;
    }
    if (peer == PeerCloseState::RESET) {
        sample.state = STAT_RESET;
    } else if (peer == PeerCloseState::CLOSED || state == SOCK_STAT_CLOSE) {
        sample.state = STAT_CLOSED;
    } else if (state == SOCK_STAT_BROKEN) {
        sample.state = STAT_BROKEN;
    } else if (state == SOCK_STAT_SHUTDOWN || sample.close_directions != 0) {
        sample.state = STAT_SHUTDOWN;
    } else if (state == SOCK_STAT_ESTABLISHED || state == SOCK_STAT_INIT) {
        sample.state = STAT_ESTABLISHED;
    }

    row = sample;
    return true;
}

/* fd 世代号表(per-fd epoch): 按 fd 索引, 仅同一 fd 被复用(重新构造 UrmaSocket)时自增,
 * 低 7 位随 user_ctx 盖章 (SenderCRContext.gen / WriteImmData::ubsocket.gen 均为 7 位域),
 * fd 复用后新旧 socket 世代不同, CQE 分发时比对即可识别并丢弃上一连接的晚到 CQE。
 * 误放行需要同一 fd 在晚到 CQE 存活窗口内被复用 128 次, 实际不可达; 表容量与
 * FD_CAPACITY_HARD_LIMIT 对齐, 支持 fd 范围内索引一一对应,
 * 不存在不同 fd 互相污染世代的问题(全局计数方案在连接风暴下 128 次构造即回绕)。
 * 注意: fd >= kFdEpochTableSize 时 & 掩码会别名到另一 fd 的表项, 当前 ArraySet
 * 硬上限保证这类 fd 无法注册。 */
static constexpr uint32_t kFdEpochTableSize = FD_CAPACITY_HARD_LIMIT;
static constexpr uint8_t kFdGenerationMask = 0x7FU;
static std::atomic<uint8_t> g_fd_cqe_epochs[kFdEpochTableSize];

static uint8_t NextFdGeneration(int fd) noexcept
{
    if (fd < 0) {
        return 0;
    }
    auto &epoch = g_fd_cqe_epochs[static_cast<uint32_t>(fd) & (kFdEpochTableSize - 1)];
    return static_cast<uint8_t>(epoch.fetch_add(1, std::memory_order_relaxed) & kFdGenerationMask);
}

UrmaSocket::UrmaSocket(int fd) noexcept : SocketBase(fd, SocketProtocol::URMA), cqe_generation_(NextFdGeneration(fd))
{
    socket_flags = 0;

    remote_user_tseg.attr.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE | URMA_ACCESS_ATOMIC;
    remote_user_tseg.attr.bs.user_token_id = 1U;

    /* 新 URMA socket 复用该 fd 号：清除上一轮关闭留下的 retired 标记 */
    UrmaBackend::Instance().ClearFdRetired(fd);
}

Result UrmaSocket::Initialize() noexcept
{
    /* keepalive info allocated early (independent of buf size negotiation) */
    auto aliveMgr = UrmaBackend::Instance().GetAliveManager();
    if (aliveMgr != nullptr && aliveMgr->KeepAliveEnable()) {
        alive_Info_ = new (std::nothrow) UrmaAliveInfo();
        if (UNLIKELY(alive_Info_ == nullptr)) {
            UBS_SLOG_ERR("Failed to allocate keepalive info, so socket initialization aborts; check memory pressure. ( " << LogInfo() << " )");
            return UBS_MALLOC_FAILED;
        }
    }
    /* send/recv buffers are allocated in InitBufs() after Negotiate determines the agreed size */
    return UBS_OK;
}

uintptr_t UrmaSocket::LocalRecvBufAddr() const noexcept
{
    if (ResolveConnBufModeOnce() == ConnBufMode::SHARED_CONN_BUF) {
        auto *pool = UrmaBackend::Instance().GetConnBufPool();
        return pool != nullptr ? reinterpret_cast<uintptr_t>(pool->GetBufStartAddr()) : 0;
    }
    return recv_buf_addr_;
}

Result UrmaSocket::InitBufs(uint32_t buf_kb) noexcept
{
    conn_buf_size_ = buf_kb * 1024;
    /* wire buffer_offset is a 17-bit field in alloc-unit slots: cap each ring to the addressable range */
    const uint64_t max_ring_bytes = (1ULL << 17) * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    if (UNLIKELY(conn_buf_size_ > max_ring_bytes)) {
        UBS_SLOG_ERR("Negotiated buffer size exceeds the wire offset addressing limit, so InitBufs aborts; reduce the negotiated size or alloc unit. ( "
                     << LogInfo() << ", conn_buf_size=" << conn_buf_size_ << ", max_ring_bytes=" << max_ring_bytes
                     << ", alloc_unit=" << UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT << " )");
        return UBS_ERROR;
    }

    if (ResolveConnBufModeOnce() == ConnBufMode::SHARED_CONN_BUF) {
        /* Shared conn-buf owns both arenas in UrmaBackend::GetConnBufPool(). Keep no
         * per-socket recv ring or send ring; control/data pages are acquired from the pool. */
        UBS_VLOG_DEBUG("urma_socket fd=%d shared conn-buf skips per-socket recv/send buffers", raw_socket_);
        return UBS_OK;
    }

    if (recv_buf_addr_ != 0) {
        return UBS_OK; /* recv already allocated */
    }

    /* Historical layout: one contiguous allocation holds recv then send ring. */
    auto *buffer = UrmaBackend::Instance().GetAllocator()->direct_allocate(conn_buf_size_ * 2U);
    if (UNLIKELY(buffer == nullptr)) {
        UBS_SLOG_ERR("Failed to allocate the receive/send buffer arena, so socket init aborts; check memory pressure. ( "
                     << LogInfo() << " )");
        recv_buf_addr_ = 0;
        return UBS_MALLOC_FAILED;
    }
    recv_buf_addr_ = reinterpret_cast<uintptr_t>(buffer);
    const uintptr_t send_addr = recv_buf_addr_ + conn_buf_size_;

    UrmaSockBuf *base_ring_buf = nullptr;
    try {
        base_ring_buf = new (std::nothrow) UrmaSockRingBuf(conn_buf_size_);
    } catch (...) {
        base_ring_buf = nullptr;
    }
    if (UNLIKELY(base_ring_buf == nullptr)) {
        UBS_SLOG_ERR("Urma socket ring buffer allocation failed, so init rolls back; check conn_buf_size and OOM. ( "
                     << LogInfo() << " )");
        UrmaBackend::Instance().GetAllocator()->direct_release(buffer);
        recv_buf_addr_ = 0;
        return UBS_MALLOC_FAILED;
    }
    UrmaSockBufPtr ring = new (std::nothrow) UrmaSockContinuousBuf(base_ring_buf, send_addr);
    if (UNLIKELY(ring == nullptr)) {
        UBS_SLOG_ERR("Urma socket ring buffer allocation failed, so init rolls back; check conn_buf_size and OOM. ( "
                     << LogInfo() << " )");
        delete base_ring_buf;
        UrmaBackend::Instance().GetAllocator()->direct_release(buffer);
        recv_buf_addr_ = 0;
        return UBS_MALLOC_FAILED;
    }
    auto *seg = UrmaBackend::Instance().GetAllocator()->get_local_target_seg(context_, send_addr);
    if (UNLIKELY(seg == nullptr)) {
        UBS_SLOG_ERR("get_local_target_seg failed for the send ring, so init rolls back; verify context and registered memory. ( "
                     << LogInfo() << " )");
        ring = nullptr;
        UrmaBackend::Instance().GetAllocator()->direct_release(buffer);
        recv_buf_addr_ = 0;
        return UBS_MALLOC_FAILED;
    }
    send_buf_ = std::move(ring);
    send_buf_addr_ = send_addr;
    UBS_VLOG_DEBUG("urma_socket fd=%d init recv/send buf %u KB contiguous", raw_socket_, buf_kb);

    return UBS_OK;
}

void UrmaSocket::UnInitialize() noexcept
{
    /* Drop this socket's TX-credit wait registration: the node is embedded here, so it must leave
     * the limiter's queue before the memory goes away (and a parked writer can only be woken through
     * this fd). Idempotent with OnLocalClose(). */
    fc_tx_credit_.UnregisterWaiter();
    /* Connection teardown: disconnect fallback releases pending block_refs (acks never
     * arrive on an abnormal disconnect). Must run BEFORE DeferDestroyUrmaResources()
     * detaches the send bundle, otherwise the fallback never executes; MarkFdRetired
     * (PostCloseToPeer) has already quiesced the poller, so this walk races with
     * nothing. */
    ReleasePendingTxMsgs();
    ReleaseConnBufResources();
    /* 重量级传输资源销毁(detach + reaper)不在此线程同步执行：server 侧析构常发生在 brpc
     * worker 线程上，同步 delete jetty/jfr/jfs 会长时间占住 worker，饿死 epoll/读线程。 */
    DeferDestroyUrmaResources();
    alive_Info_ = nullptr;

    if (event_fd_ >= 0) {
        LibcApi::close(event_fd_);
        event_fd_ = -1;
    }
}

UrmaSocket::DetachedUrmaResources UrmaSocket::DetachUrmaResources(bool include_io_buffers) noexcept
{
    DetachedUrmaResources res;
    std::lock_guard<std::mutex> guard(ctrl_mutex_);
    socket_flags.fetch_and(~URMA_SOCKET_MASK_BIND_REMOTE, std::memory_order_acq_rel);

    /* Only detach (O(1)) under the lock; the actual delete happens outside ctrl_mutex_. */
    res.jetty = std::move(jetty_);
    jetty_ = nullptr;
    res.context = std::move(context_);
    context_ = nullptr;
    local_ctrl_target_seg_ = nullptr;

    if (include_io_buffers) {
        res.send_buf = std::move(send_buf_);
        send_buf_ = nullptr;
        send_buf_addr_ = 0;
        res.buffer = reinterpret_cast<void *>(recv_buf_addr_);
        recv_buf_addr_ = 0;
        if (res.buffer != nullptr) {
            res.allocator = UrmaBackend::Instance().GetAllocator();
        }
    }
    return res;
}

void UrmaSocket::DestroyDetachedUrmaResources(DetachedUrmaResources &&res) noexcept
{
    PROF_START(UB_DESTROY_RES);
    if (res.jetty != nullptr) {
        res.jetty->Destroy();
    }
    /* Release the detached references only after the destroy calls complete. */
    res.jetty = nullptr;
    res.context = nullptr;
    if (res.buffer != nullptr && res.allocator != nullptr) {
        res.allocator->direct_release(res.buffer);
    }
    res.send_buf = nullptr;
    res.buffer = nullptr;
    res.allocator = nullptr;
    PROF_END(UB_DESTROY_RES, true);
}

void UrmaSocket::DeferDestroyUrmaResources() noexcept
{
    DetachedUrmaResources res = DetachUrmaResources(true);
    if (res.jetty == nullptr && res.send_buf == nullptr && res.context == nullptr && res.buffer == nullptr) {
        return;
    }

    UrmaResourceReaper::Instance().Submit(
        [res = std::move(res)]() mutable { DestroyDetachedUrmaResources(std::move(res)); });
}

void UrmaSocket::OnLocalClose() noexcept
{
    /* 在 fd 从 ArraySet 摘除前标记 retired：关闭收尾阶段晚到的 CQE 可安全降级 */
    UrmaBackend::Instance().MarkFdRetired(raw_socket_);
    MergeLocalCloseState(LocalCloseState::SHUT_RDWR);
    {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        statistics_.DecreaseConnectionCount();
    }
    /* 注销 TX 额度等待登记：fd 关闭后无法再被唤醒，遗留条目会累积并在 Release 时白占唤醒名额。 */
    fc_tx_credit_.UnregisterWaiter();
    /* 主动取消 shared conn-buf 的 send waiter：否则 SocketWakeRef 持有的 socket 强引用会
     * 与 provider 形成环，refcount 降不到 0，析构链上的 OnSocketClose 永远不执行。 */
    if (tx_buf_provider_ != nullptr) {
        tx_buf_provider_->CancelWait();
    }
}

/* 对端状态推进: 终态 (CLOSED/RESET) 吸收后续事件, 其余按偏序前进。
 * CAS 无锁: 错误 CQE 与 CLOSE/SHUTDOWN 可能来自不同 poller 线程。 */
void UrmaSocket::AdvancePeerCloseState(PeerCloseState next) noexcept
{
    auto cur = peer_close_.load(std::memory_order_relaxed);
    while (true) {
        if (cur == PeerCloseState::CLOSED || cur == PeerCloseState::RESET) {
            /* 终态吸收: 已上报的读语义 (EOF / ECONNRESET) 不被后续事件翻转 */
            return;
        }
        if (peer_close_.compare_exchange_weak(cur, next, std::memory_order_release, std::memory_order_relaxed)) {
            return;
        }
    }
}

/* 本端半关闭置位: 位或合并 (SHUT_WR + SHUT_RD → SHUT_RDWR), 幂等 */
void UrmaSocket::MergeLocalCloseState(LocalCloseState next) noexcept
{
    auto cur = local_close_.load(std::memory_order_relaxed);
    while (true) {
        auto merged = static_cast<LocalCloseState>(static_cast<uint8_t>(cur) | static_cast<uint8_t>(next));
        if (merged == cur) {
            return; /* 已置位 */
        }
        if (local_close_.compare_exchange_weak(cur, merged, std::memory_order_release, std::memory_order_relaxed)) {
            return;
        }
    }
}

void UrmaSocket::OnPeerClose() noexcept
{
    /* 对端有序关闭 (CLOSE opcode) — 数据已排尽 */
    AdvancePeerCloseState(PeerCloseState::CLOSED);
    NotifyClosed();
}

void UrmaSocket::OnPeerReset() noexcept
{
    /* 连接级错误 CQE 路径 — 异常断开 */
    AdvancePeerCloseState(PeerCloseState::RESET);
    NotifyClosed();
}

/* CLOSE/SHUTDOWN 通知的序号发生器: 独立于数据通道 */
static std::atomic<uint32_t> g_ctrl_seq_gen{0};

int UrmaSocket::SetLingerOpt(const struct linger &value) noexcept
{
    linger_ = value;
    return 0;
}

int UrmaSocket::GetLingerOpt(struct linger &value) noexcept
{
    value = linger_;
    return 0;
}

Result UrmaSocket::PostCtrlOnlyNotification(IOOpcode opcode, OneSideSenderType notify) noexcept
{
    std::lock_guard<std::mutex> guard(ctrl_mutex_);
    if (!IsBindRemote() || jetty_ == nullptr ||
        ((opcode == KEEP_ALIVE || opcode == KEEP_ALIVE_ACK) && !CanKeepAlive())) {
        return UBS_ERROR;
    }

    /* 零 payload SEND_WITH_IMM: 不占 send_buf, 仅 imm 上线; 对端只消费
     * imm.ubsocket.opcode, 其余位域无消费者, 构造时置 0。 */
    auto seq_no = g_ctrl_seq_gen.fetch_add(1, std::memory_order_relaxed);
    WriteImmData imm_data{opcode, 0, 0, 0};

    urma_sg_t src_sg = {};
    src_sg.num_sge = 0;
    urma_send_wr_t send_wr = {};
    send_wr.src = src_sg;
    send_wr.target_hint = 0;
    send_wr.imm_data = imm_data.data;

    /* user_ctx 供本地发送 CQE 路由: CLOSE 凭 fd 释放 pending-close hold,
     * SHUTDOWN/KEEP_ALIVE 仅做世代校验、无资源释放。 */
    const auto user_ctx = SenderCRContext{notify, seq_no, raw_socket_, CqeGeneration()}.value;
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) send ctrl notification (opcode %u) via send_imm", raw_socket_,
                   static_cast<unsigned>(opcode));

    auto urma_ret = jetty_->PostSendImm(send_wr, user_ctx, 1);
    if (urma_ret != URMA_SUCCESS) {
        UBS_SLOG_ERR("[URMA_API] PostSendImm for a ctrl notification failed, so the control message is not delivered; inspect URMA device health and jetty state. ( "
                     << LogInfo() << ", urma_ret=" << urma_ret << " )");
        return UBS_ERROR;
    }
    return UBS_OK;
}

bool UrmaSocket::PostCloseToPeer(int timeout_ms) noexcept
{
    /* uninit 路径不经过 OnLocalClose；此处幂等标记，覆盖 ReleaseAll 前后残留的 CQE */
    UrmaBackend::Instance().MarkFdRetired(raw_socket_);

    /* 跳过条件: 未建链 / jetty 无效 / 对端已关 (幂等) / 连接已 reset (对端不可达,
     * drain 空等无意义, post 必失败)。send buffer 可能已因空闲回收而不存在, 这不阻止
     * 发送无 payload 的 CLOSE 通知。 */
    if (!IsBindRemote() || jetty_ == nullptr || IsPeerClosed() || IsPeerReset()) {
        return false;
    }

    /*
     * SO_LINGER 语义分流 (默认调用 timeout_ms<0 时按 linger_ 影子配置):
     *  - onoff=1 && linger=0 → abortive (对齐 TCP RST): 跳过 drain 与 CLOSE post,
     *    本端销毁传输资源后对端收错误 CQE → OnPeerReset → readv 返回 ECONNRESET
     *  - onoff=1 && linger>0 → drain timeout = linger*1000ms (对齐 TCP 阻塞 close)
     *  - onoff=0 (默认)      → 不等待 drain, 立即 post (对齐 TCP close 立即返回;)
     * 显式 timeout_ms>=0 仅覆盖 graceful drain 超时。
     */
    uint32_t drain_ms = 0;
    if (timeout_ms >= 0) {
        drain_ms = static_cast<uint32_t>(timeout_ms);
    } else if (IsAbortiveLinger(linger_)) {
        UBS_SLOG_WARN("Abortive close (SO_LINGER {1,0}) skips posting CLOSE to the peer; expect RST-like teardown on the remote side. ( "
                      << LogInfo() << " )");
        return false;
    } else {
        drain_ms = LingerToDrainTimeoutMs(linger_);
    }

    /*
     * 有序关闭: 限时排空在途占用 (所有已发数据被对端 POST_WRITE/WRITE_IN_BAND_ACK 释放后
     * 再 post CLOSE)。超时兜底保证 close 不会无限阻塞。
     */
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(drain_ms);
    auto *send_ring = send_buf_.Get();
    if (drain_ms > 0 && send_ring != nullptr && send_ring->Used() > 0) {
        while (send_ring->Used() > 0) {
            if (std::chrono::steady_clock::now() >= deadline) {
                UBS_SLOG_WARN("Send-ring drain timed out before close, so CLOSE is posted with data still in flight; peer may still be processing buffered sends. ( "
                              << LogInfo() << ", drain_ms=" << drain_ms << ", remaining_used_bytes=" << send_ring->Used() << " )");
                break;
            }
            usleep(1000); /* 1ms 轮询 */
        }
    }

    /*
     * pending-close hold: fd 已从 ArraySet 移除, 本 close 调用链返回后本地 SocketPtr 释放,
     * 若无 hold, ~UrmaSocket 会立刻销毁 jetty 并 flush 的 CLOSE WR — 对端将收到
     * 错误 CQE (ECONNRESET) 而非 graceful EOF。注册表持引用直至 CLOSE 发送 CQE 到达。
     * 先登记再 post: 发送 CQE 由 poller 线程异步消费, 避免因 post 返回早于登记,
     * ReleasePendingClose 会因查不到条目而静默放过, 随后登记的 hold 永无人释放。
     */
    UrmaBackend::Instance().HoldPendingClose(raw_socket_, this);

    /* 空 ctrl 消息 post CLOSE (imm 携带 CLOSE opcode) */
    if (PostCtrlOnlyNotification(CLOSE, CLOSE_NOTIFY) != UBS_OK) {
        UrmaBackend::Instance().ReleasePendingClose(raw_socket_); /* post 失败不会有 CQE, 回滚 hold */
        return false;
    }

    /*
     * fd placeholder: post 成功后把 fd 号换成 /dev/null (dup3)。原 TCP socket 被内核关闭
     * (FIN 发出), fd 号保持占用直至 hold 释放路径 close — close 返回到 CLOSE CQE 到达的
     * 窗口期内, 该 fd 号不可被内核复用, 陈旧 CQE 不会误路由到新建连接。占位失败或发送 CQE
     * 已抢先释放 hold (WR 已完成) 时返回 false, 由调用方负责 close(fd)。
     */
    const bool placeholder_taken = UrmaBackend::Instance().TakeFdPlaceholder(raw_socket_);

    /* linger{1,N} 阻塞语义: 等 CLOSE WR 上屏 (发送 CQE 释放 hold) 或超时, 与 drain 共享预算 */
    if (drain_ms > 0) {
        while (UrmaBackend::Instance().HasPendingClose(raw_socket_)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                UBS_SLOG_WARN("Timed out waiting for the CLOSE send CQE, so the fd placeholder may not be taken; socket remains held until CQE or sweep. ( "
                              << LogInfo() << ", drain_ms=" << drain_ms << " )");
                break;
            }
            usleep(1000);
        }
    }
    return placeholder_taken;
}

int UrmaSocket::Shutdown(int how) noexcept
{
    if (how != SHUT_WR && how != SHUT_RDWR && how != SHUT_RD) {
        errno = EINVAL;
        return -1;
    }
    if (!IsBindRemote()) { /* 未建链 shutdown → ENOTCONN */
        errno = ENOTCONN;
        return -1;
    }

    const bool doWr = (how == SHUT_WR || how == SHUT_RDWR);
    const bool doRd = (how == SHUT_RD || how == SHUT_RDWR);
    if (doWr && !IsWriteShutdown()) {
        if (jetty_ == nullptr) { /* 传输资源已销毁视作断链 */
            errno = ENOTCONN;
            return -1;
        }
        /* 先关门再 post: 与并发 writev 竞争时尽早阻断新数据  */
        MergeLocalCloseState(LocalCloseState::SHUT_WR);
        if (PostShutdownWriteToPeer() != UBS_OK) {
            /* best-effort: 半关闭本端语义已生效, 通知失败仅记录 */
            UBS_SLOG_ERR("[URMA_API] Post SHUTDOWN to peer failed, so half-close is local-only; peer may keep sending until it detects closure. ( "
                         << LogInfo() << " )");
        }
    }
    if (doRd && !IsReadShutdown()) {
        /* SHUT_RD 仅本端生效 (后续 read 返回 EOF), 对对端无可靠通知 */
        MergeLocalCloseState(LocalCloseState::SHUT_RD);
    }
    return 0;
}

Result UrmaSocket::PostShutdownWriteToPeer() noexcept
{
    /* 对端已关/reset: 通知不可达, 跳过 post (本端半关闭态已置, 语义仍成立) */
    if (IsPeerClosed() || IsPeerReset()) {
        return UBS_OK;
    }

    return PostCtrlOnlyNotification(SHUTDOWN, SHUTDOWN_NOTIFY);
}

void UrmaSocket::OnPeerShutdownWrite() noexcept
{
    /* 对端半关闭 (SHUTDOWN opcode, FIN-like) — 数据排尽后 readv 返回 0/EOF。
     * 区别于 CLOSE: 对端仍可接收, 本端 close 仍需 post CLOSE (只有 CLOSED 才抑制) */
    AdvancePeerCloseState(PeerCloseState::SHUT_WR);
    PROF_START(___URMA_EVENT_CLOSED);
    FetchOrReachEpollEvents(EPOLLRDHUP);
    (void)eventfd_write(event_fd_, 1);
    PROF_END(___URMA_EVENT_CLOSED, true);
}

Result UrmaSocket::BindConnBufResources() noexcept
{
    if (TxBufValid() || rx_data_handler_ != nullptr) {
        return UBS_OK;
    }

    const ConnBufMode mode = ResolveConnBufModeOnce();
    auto *pool = UrmaBackend::Instance().GetConnBufPool();
    auto *tx_ops = dynamic_cast<UrmaTxOps *>(tx_.GetTxOps());
    if (UNLIKELY(tx_ops == nullptr)) {
        UBS_SLOG_ERR("UrmaSocket: tx ops is not UrmaTxOps, fd=" << raw_socket_);
        return UBS_ERROR;
    }

    UrmaSharedJettyPool *shared_pool = nullptr;
    if (mode == ConnBufMode::SHARED_CONN_BUF) {
        if (UNLIKELY(pool == nullptr)) {
            UBS_SLOG_ERR("UrmaSocket: shared conn-buf mode needs an initialized arena, fd=" << raw_socket_);
            return UBS_ERROR;
        }
        auto abstract_pool = UrmaBackend::Instance().GetJettyPool();
        if (UNLIKELY(abstract_pool == nullptr)) {
            UBS_SLOG_ERR("UrmaSocket: shared conn-buf mode needs a shared jetty pool, fd=" << raw_socket_);
            return UBS_ERROR;
        }
        shared_pool = RefStaticCastToRaw<UrmaSharedJettyPool>(abstract_pool);
        tx_buf_provider_ = CreateSharedConnBufSendBufProvider(*this, *pool);
        rx_data_handler_ = CreateSharedConnBufRxDataPath(*this, *pool);
    } else {
        tx_buf_provider_ = CreateDedicatedSendBufProvider(*this);
        rx_data_handler_ = CreateRingRxDataPath(*this);
    }

    if (UNLIKELY(!TxBufValid() || rx_data_handler_ == nullptr)) {
        UBS_SLOG_ERR("UrmaSocket: create conn-buf resources failed, fd=" << raw_socket_);
        ReleaseConnBufResources();
        return UBS_ERROR;
    }

    auto *rx_ops = GetUrmaRxOps();
    if (rx_ops != nullptr) {
        rx_ops->SetConnBuf(mode, pool, shared_pool);
    }
    tx_ops->SetConnBufResources(mode == ConnBufMode::SHARED_CONN_BUF, *tx_buf_provider_);
    conn_buf_mode_ = mode;
    return UBS_OK;
}

void UrmaSocket::ReleaseConnBufResources() noexcept
{
    InFlightReleaseSink sink{this, ReleaseCloseHeadBlockRefs};
    if (TxBufValid()) {
        tx_buf_provider_->OnSocketClose(sink);
    }
    auto *tx_ops = dynamic_cast<UrmaTxOps *>(tx_.GetTxOps());
    if (tx_ops != nullptr) {
        tx_ops->ClearConnBufResources();
    }
    auto *rx_ops = GetUrmaRxOps();
    if (rx_ops != nullptr) {
        rx_ops->DiscardPendingEvents();
    }
    rx_data_handler_.reset();
    tx_buf_provider_.reset();
}

Result UrmaSocket::CreateUrmaResources()
{
    if (context_ == nullptr) {
        UBS_SLOG_ERR("Urma context is missing, so URMA resource creation aborts; verify GetUrmaContext and backend readiness. ( " << LogInfo() << " )");
        return UBS_ERROR;
    }

    UrmaJfcPtr jfc;
    auto ret = UrmaBackend::Instance().GetPollerSet()->SelectJfc(context_, jfc);
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("JFC poller selection failed, so URMA resource creation aborts; check poller pool and context binding. ( " << LogInfo() << " )");
        return ret;
    }
    auto jetty_pool = UrmaBackend::Instance().GetJettyPool();
    if (UNLIKELY(jetty_pool == nullptr)) {
        UBS_SLOG_ERR("Jetty pool is not ready, so URMA resource creation aborts; wait for jetty pool initialization. ( " << LogInfo() << " )");
        return UBS_ERROR;
    }

    /* the trans mode and tp type are negotiated per connection, so pass them on every call */
    UrmaJettyOptions jetty_options;
    jetty_options.transport_mode = GetUrmaTransMode();
    jetty_options.tp_type = GetUrmaTpType();
    jetty_options.link_priority = (UrmaSetting::UBS_LINK_PRIORITY == UBSOCKET_LINK_PRIORITY_NOT_SET) ?
                                      UINT8_MAX :
                                      static_cast<uint8_t>(UrmaSetting::UBS_LINK_PRIORITY);
    jetty_options.local_fd = static_cast<uint32_t>(raw_socket_);
    ret = jetty_pool->AcquireJetty(jfc, jetty_options, jetty_);
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("Jetty acquisition from the pool failed, so URMA resource creation aborts; check jetty pool capacity and JFC binding. ( "
                     << LogInfo() << " )");
        return ret;
    }

    ret = BindConnBufResources();
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("Binding conn-buf resources failed, so URMA resource creation aborts; check shared conn-buf pool and jetty binding. ( "
                     << LogInfo() << " )");
        jetty_pool->ReleaseJetty(jetty_);
        jetty_ = nullptr;
        return ret;
    }

    UBS_SLOG_DEBUG("URMA socket resources created, so jetty and JFC are ready for negotiate and data path. ( "
                   << LogInfo() << " )");
    return UBS_OK;
}

UrmaRxOps *UrmaSocket::GetUrmaRxOps() noexcept
{
    return reinterpret_cast<UrmaRxOps *>(rx_.GetRxOps());
}

void UrmaSocket::DestroyUrmaResources()
{
    ReleaseConnBufResources();
    /* Synchronous cleanup for error paths (exchange failure / async connect Abort). Keep the
     * "resources are gone when this returns" semantics, but do NOT hold ctrl_mutex_ across the
     * heavyweight delete: detach under the lock, destroy outside it. */
    DetachedUrmaResources res = DetachUrmaResources(false);
    DestroyDetachedUrmaResources(std::move(res));
}

bool UrmaSocket::IsBindRemote()
{
    return (socket_flags.load(std::memory_order_acquire) & URMA_SOCKET_MASK_BIND_REMOTE) != 0;
}

int UrmaSocket::NotifySocketReadable()
{
    PROF_START(___URMA_EVENT_WRITE);
    auto current_events = events_.load(std::memory_order_acquire);
    if ((current_events & EPOLLIN) == 0) { // 未关注 IN 事件，仅记录可读不通知eventfd
        socket_readable_ready_.store(true, std::memory_order_release);
        if ((events_.load(std::memory_order_acquire) & EPOLLIN) != 0) { // double check
            if (socket_readable_ready_.exchange(false, std::memory_order_acq_rel)) {
                FetchOrReachEpollEvents(EPOLLIN);
                auto ret = DeliverReadable();
                PROF_END(___URMA_EVENT_WRITE, true);
                return ret;
            }
        }
        PROF_END(___URMA_EVENT_WRITE, true);
        return 0;
    }

    FetchOrReachEpollEvents(EPOLLIN);
    auto ret = DeliverReadable();
    PROF_END(___URMA_EVENT_WRITE, true);
    return ret;
}

int UrmaSocket::DeliverReadable()
{
    /*
     * The poll this socket is registered on may deliver the readable event inline (dispatcher
     * mode, its own epoll_wait thread); otherwise keep the eventfd notification semantics.
     */
    auto notifier = readable_notifier_.load(std::memory_order_acquire);
    if (notifier != nullptr && notifier->NotifyReadable(*this)) {
        return 0;
    }
    return eventfd_write(event_fd_, 1);
}

void UrmaSocket::HandleRecvCqe(const WriteImmData &imm)
{
    switch (imm.ubsocket.opcode) {
        case PRE_WRITE:
            HandlePreWrite(imm);
            break;
        case POST_WRITE:
        case POST_WRITE_COMPOSE:
            HandlePostWrite(imm);
            break;
        case WRITE_IN_BAND:
        case PRE_WRITE_COMPOSE:
            HandleWriteInBand(imm);
            break;
        case WRITE_IN_BAND_ACK:
            HandleWriteInBandAck(imm);
            break;
        case CLOSE:
            OnPeerClose();
            break;
        case SHUTDOWN:
            OnPeerShutdownWrite();
            break;
        case KEEP_ALIVE:
            UrmaBackend::Instance().GetAliveManager()->SendResponsePacket(this);
            break;
        case KEEP_ALIVE_ACK:
            UrmaBackend::Instance().GetAliveManager()->HandleAckPacket(this);
            break;
        default:
            UBS_SLOG_ERR("Poll received an unknown immediate-message opcode, so the notification is ignored; check protocol version mismatch. ( "
                         << LogInfo() << ", opcode=" << imm.ubsocket.opcode << " )");
            break;
    }
}

void UrmaSocket::HandlePreWrite(const WriteImmData &imm)
{
    PROF_START(_URMA_IMM_REACH_PROC);
    auto rdma_rx_ops = reinterpret_cast<UrmaRxOps *>(rx_.GetRxOps());
    auto recv_ctl_off = static_cast<uint32_t>(imm.ubsocket.buffer_offset * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    if (UNLIKELY(recv_ctl_off >= conn_buf_size_)) {
        UBS_SLOG_ERR("Pre-write immediate points outside the recv buffer, so the control message is dropped; verify peer offset encoding. ( "
                     << LogInfo() << ", opcode=" << static_cast<unsigned>(imm.ubsocket.opcode)
                     << ", buffer_offset=" << static_cast<unsigned>(imm.ubsocket.buffer_offset)
                     << ", off_by_bytes=" << recv_ctl_off << " )");
        return;
    }
    auto req = reinterpret_cast<UrmaCtrlMessage *>(recv_buf_addr_ + recv_ctl_off);
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) recv req write_imm(%u:%u) seq(%lu)", raw_socket_,
                   static_cast<unsigned>(imm.ubsocket.opcode), static_cast<unsigned>(imm.ubsocket.buffer_offset),
                   static_cast<unsigned long>(req->head.sequence_no));
    auto res = rdma_rx_ops->DataReached(this, req->head.sequence_no, imm.data);
    /*
     * Only genuine failures are logged. UBS_LATER_SEQ (stored out of order) and UBS_DEFERRED
     * (enqueued, handled by the ReadV drain in Dispatcher mode) are non-fatal although their
     * codes are negative.
     */
    if (UNLIKELY(res != UBS_OK && res != UBS_LATER_SEQ && res != UBS_DEFERRED)) {
        UBS_SLOG_ERR("Processing a large IO control message failed, so data reach handling is incomplete; inspect RxOps error path. ( "
                     << LogInfo() << ", res=" << res << " )");
    }
    PROF_END(_URMA_IMM_REACH_PROC, true);
}

namespace {
/* Return the block refs carried by a data-message head. Only gated messages (PRE_WRITE / LARGE)
 * charged the TX gate for their READ payload, so only they return credit; COMPOSE is ungated and
 * its ack must not inflate the pool. ACK paths use the CQE release shard to avoid a global CAS per
 * completion; teardown paths return directly to the pool. */
void ReleaseHeadBlockRefs(void *ctx, UrmaMessageHead *head, bool useReleaseShard, bool releaseCredit) noexcept
{
    (void)ctx;
    if (head == nullptr) {
        return;
    }
    const auto user_ctx = UnpackUserCtx(__atomic_load_n(&head->ms_ctx, __ATOMIC_ACQUIRE));
    if (user_ctx != 0 && user_ctx != URMA_INLINE_USER_CTX_SENTINEL) {
        auto *block_refs_ptr = reinterpret_cast<std::vector<BlockRef> *>(user_ctx);
        auto *urma_sock = static_cast<UrmaSocket *>(ctx);
        const bool returnCredit = releaseCredit;
        uint64_t releasedBytes = 0;
        for (auto &block_ref : *block_refs_ptr) {
            if (returnCredit) {
                releasedBytes += block_ref.length;
            }
            block_ref.block->DecRef();
        }
        if (releasedBytes != 0) {
            PROF_START(URMA_TX_FC_ACK);
            PROF_START(URMA_TX_FC_ACK_INFLIGHT);
            /* Claim first: the error path may have drained this socket already. */
            urma_sock->FcTxCredit().ReturnAckedTxCredit(releasedBytes, useReleaseShard);
            PROF_END(URMA_TX_FC_ACK_INFLIGHT, true);
            PROF_END(URMA_TX_FC_ACK, true);
        }
        delete block_refs_ptr;
    }
    __atomic_fetch_and(&head->ms_ctx, URMA_MS_CTX_SIZE_MASK, __ATOMIC_RELAXED);
}

/* Provider-based ACK path: return block refs and, for gated messages, TX credit (shard release). */
void ReleaseAckHeadBlockRefs(void *ctx, UrmaMessageHead *head, bool releaseCredit) noexcept
{
    ReleaseHeadBlockRefs(ctx, head, true, releaseCredit);
}

/* Teardown path: no CQE thread/shard to fold from later, return credit directly. The head is still
 * valid here, so charge eligibility comes from the original opcode (compose is ungated). */
void ReleaseCloseHeadBlockRefs(void *ctx, UrmaMessageHead *head) noexcept
{
    const bool releaseCredit = head != nullptr && head->opcode == static_cast<uint64_t>(PRE_WRITE);
    ReleaseHeadBlockRefs(ctx, head, false, releaseCredit);
}

bool ValidateProviderAckHead(const WriteImmData &imm, bool expect_refs, AckSlot &slot, uintptr_t &user_ctx_out) noexcept
{
    if (slot.head == nullptr) {
        return false;
    }
    user_ctx_out = UnpackUserCtx(__atomic_load_n(&slot.head->ms_ctx, __ATOMIC_ACQUIRE));
    if (user_ctx_out == 0) {
        return false;
    }
    if (!expect_refs && user_ctx_out != URMA_INLINE_USER_CTX_SENTINEL) {
        return false;
    }
    const auto slot_seq = slot.head->sequence_no;
    return (slot_seq & URMA_IMM_ACK_SEQ_MASK) == imm.ubsocket.seq;
}
} // namespace

/* ========= Table-free ack dedup: slot in-flight flag + seq comparison ========= */

void UrmaSocket::ReleasePendingTxMsgs() noexcept
{
    /* Disconnect fallback: acks never arrive on an abnormal disconnect, leaving the
     * block_refs of in-flight data messages unclaimed. Take the ring's in-flight
     * accounting window [reclaim, alloc), walk the slots inside it chained by
     * head.message_size, and DecRef+delete the block_refs of data messages holding
     * real pointers; sentinel and cleared slots are skipped. Destruction is
     * single-threaded and lock-free; must run before the send bundle is handed to the reaper. */
    if (send_buf_ == nullptr || send_buf_addr_ == 0) {
        return;
    }
    send_buf_->FlushDeferredReleases();
    const uint64_t chunk = UrmaSockBuf::kChunkSize;
    const uint64_t cap_mask = send_buf_->Capacity() - 1;
    uint64_t pos = 0;
    uint64_t alloc_tail = 0;
    if (!send_buf_->PendingWindow(pos, alloc_tail)) {
        return;
    }
    /* Each gated (PRE_WRITE) reclaimed slot charged the TX gate for the READ payload its block_refs
     * describe; sum those lengths (identical to the charge) and return the socket's total in one
     * shot instead of one CAS per slot. Compose slots are ungated and contribute nothing. The
     * return below is a no-op while the gate is off. */
    uint64_t reclaimedBytes = 0;
    while (pos < alloc_tail) {
        auto *head = reinterpret_cast<UrmaMessageHead *>(send_buf_addr_ + (pos & cap_mask));
        /* relaxed load: teardown runs after the poller has quiesced this socket
         * (fd retired before UnInitialize), no concurrent reader/writer to pair with */
        const auto user_ctx = UnpackUserCtx(__atomic_load_n(&head->ms_ctx, __ATOMIC_RELAXED));
        if (user_ctx != 0 && user_ctx != URMA_INLINE_USER_CTX_SENTINEL) {
            auto *block_refs_ptr = reinterpret_cast<std::vector<BlockRef> *>(user_ctx);
            /* Only gated (PRE_WRITE) slots charged the TX gate; compose slots must not add to the
             * reclaimed total even though they carry block_refs. */
            const bool returnCredit = head->opcode == static_cast<uint64_t>(PRE_WRITE);
            for (auto &block_ref : *block_refs_ptr) {
                if (returnCredit) {
                    reclaimedBytes += block_ref.length;
                }
                block_ref.block->DecRef();
            }
            delete block_refs_ptr;
            /* idempotency: clear the flag so a repeated walk of the same window (the
             * fallback already ran once, or the destructor runs it again) cannot
             * double-free the same block_refs */
            __atomic_fetch_and(&head->ms_ctx, URMA_MS_CTX_SIZE_MASK, __ATOMIC_RELAXED);
        }
        const auto msg_size = head->message_size;
        if (msg_size == 0) {
            /* Since ctrl-only notifications moved to zero-payload SEND_WITH_IMM (no
             * send_buf slot), every pending slot carries a valid message_size. A zero
             * here means accounting/content mismatch (e.g. a reserved-never-written
             * region); stepping by a guessed size would misalign the walk and read
             * payload bytes as head fields, dereferencing garbage pointers. Stop. */
            UBS_SLOG_ERR("Pending TX walk hit a zero message_size slot, so reclaim stops early to avoid misaligned reads; inspect send-ring accounting. ( "
                         << LogInfo() << ", slot_offset=" << static_cast<unsigned long long>(pos & cap_mask) << " )");
            break;
        }
        pos += (msg_size + chunk - 1) / chunk * chunk;
    }
    if (reclaimedBytes != 0) {
        /* Claim first: the error path may have already drained this socket. */
        fc_tx_credit_.ReturnAckedTxCredit(reclaimedBytes, false);
    }
}

/* Table-free ack dedup validation: the slot head is written exclusively by the CPU
 * (acks never write the slot), so identity is validated by comparing slot content
 * directly: (1) null/sentinel direction check (released -> duplicate/late ack; wrong
 * direction -> misrouted-ack defense), (2) seq comparison (blocks late acks that hit
 * a reused slot). The write thread writes sequence_no first and then release-writes
 * user_ctx, so once the poller acquire-reads a non-empty value it must see the
 * matching seq. On failure, log, drop, and return nullptr. */
UrmaMessageHead *UrmaSocket::ValidateAckSlot(const WriteImmData &imm, bool expect_refs,
                                             uintptr_t &user_ctx_out) noexcept
{
    /* A late duplicate ACK may arrive after the send ring has been detach/released;
     * drop it instead of dereferencing a stale address. */
    if (UNLIKELY(send_buf_ == nullptr || send_buf_addr_ == 0)) {
        UBS_VLOG_TRACE("socket(%d) drop ack: send buffer detached (offset=%u)", raw_socket_,
                       static_cast<unsigned>(imm.ubsocket.buffer_offset));
        return nullptr;
    }
    const uint64_t send_offset =
        static_cast<uint64_t>(imm.ubsocket.buffer_offset) * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    /* Out-of-range slot: reachable only when the two ends' imm layout/version mismatch
     * (mixed-version deployment) or the peer data is corrupted */
    if (UNLIKELY(send_offset + sizeof(UrmaCtrlMessage) > conn_buf_size_)) {
        UBS_SLOG_ERR("Ack references a send-buffer offset outside the ring, so the ack is dropped; check mixed-version imm layout. ( "
                     << LogInfo() << ", send_offset=" << static_cast<unsigned long long>(send_offset) << " )");
        return nullptr;
    }
    auto *head = reinterpret_cast<UrmaMessageHead *>(send_buf_addr_ + send_offset);
    user_ctx_out = UnpackUserCtx(__atomic_load_n(&head->ms_ctx, __ATOMIC_ACQUIRE));
    /* Slot not in flight: this message's ack was already processed and the slot
     * released, i.e. a duplicate/late ack; dropping it is correct */
    if (user_ctx_out == 0) {
        UBS_SLOG_ERR("Ack targets an idle send slot, so the duplicate or late ack is dropped; this is expected after slot reuse. ( "
                     << LogInfo() << ", seq=" << static_cast<unsigned long>(imm.ubsocket.seq)
                     << ", send_offset=" << static_cast<unsigned long long>(send_offset) << " )");
        return nullptr;
    }
    /* Misrouted ack: opcode routing is one-to-one. POST_WRITE (large) carries a real
     * pointer, POST_WRITE_COMPOSE carries both forms (sentinel = all-inline compose, real
     * pointer = pointer slices); only the in-band path rejects the pointer form here. */
    if (UNLIKELY(!expect_refs && user_ctx_out != URMA_INLINE_USER_CTX_SENTINEL)) {
        UBS_SLOG_ERR("In-band ack carries an unexpected user_ctx form, so the ack is dropped as misrouted; verify opcode routing. ( "
                     << LogInfo() << ", seq=" << static_cast<unsigned long>(imm.ubsocket.seq)
                     << ", send_offset=" << static_cast<unsigned long long>(send_offset) << " )");
        return nullptr;
    }
    /* seq is plain-read: the user_ctx acquire above pairs with its release write,
     * so the matching sequence_no is already visible here */
    const auto slot_seq = head->sequence_no;
    /* Identity mismatch: a late ack hitting a reused slot; bursts of these usually
     * indicate a seq width/version mismatch between the two ends (mixed-version
     * deployment) */
    if (UNLIKELY((slot_seq & URMA_IMM_ACK_SEQ_MASK) != imm.ubsocket.seq)) {
        UBS_SLOG_ERR("Ack sequence does not match the in-flight slot, so the ack is dropped as stale or reused; check seq width and version. ( "
                     << LogInfo() << ", seq=" << static_cast<unsigned long>(imm.ubsocket.seq)
                     << ", send_offset=" << static_cast<unsigned long long>(send_offset)
                     << ", slot_seq=" << static_cast<unsigned long>(slot_seq) << " )");
        return nullptr;
    }
    return head;
}

bool UrmaSocket::CanMonitorTxAck() noexcept
{
    const auto state = State();
    return IsBindRemote() && state != SOCK_STAT_CLOSE && state != SOCK_STAT_BROKEN && !IsPeerClosed() && !IsPeerReset() &&
           local_close_.load(std::memory_order_acquire) != LocalCloseState::SHUT_RDWR;
}

bool UrmaSocket::TryMarkTxAckBroken() noexcept
{
    (void)pthread_spin_lock(&connect_state_lock_);
    const bool established = state_ == SOCK_STAT_ESTABLISHED;
    if (established) {
        state_ = SOCK_STAT_BROKEN;
    }
    (void)pthread_spin_unlock(&connect_state_lock_);
    return established;
}

void UrmaSocket::RecordLastTxTime() noexcept
{
    auto &timer = tx_ack_timer_;
    if (timer.tx_inflight_count_.load(std::memory_order_acquire) == 0) {
        return;
    }
    timer.tx_last_time_.store(ubsocket_get_timeNs(), std::memory_order_relaxed);
    if (!timer.tx_timer_added_.load(std::memory_order_relaxed)) {
        PeriodicManager::Instance().Register(*this);
    }
}

void UrmaSocket::OnDataAck() noexcept
{
    if (UrmaSetting::UBS_TX_ACK_TIMEOUT_MS == 0) {
        return;
    }
    auto &timer = tx_ack_timer_;
    timer.tx_ack_time_.store(ubsocket_get_timeNs(), std::memory_order_relaxed);
    timer.tx_inflight_count_.fetch_sub(1, std::memory_order_release);
}

void UrmaSocket::HandlePostWrite(const WriteImmData &imm)
{
    PROF_START(URMA_LARGE_ACK_PROC);
    /* POST_WRITE_COMPOSE releases the send slot/refs but must not return TX credit: compose was
     * never charged (see CreditBytesOf). The opcode is the only reliable discriminator here, since
     * the send slot may already be gone by the time the ack arrives. */
    const bool releaseCredit = imm.ubsocket.opcode != POST_WRITE_COMPOSE;
    if (TxBufValid()) {
        AckSlot slot = tx_buf_provider_->ResolveAck(imm.ubsocket.buffer_offset);
        uintptr_t user_ctx = 0;
        if (UNLIKELY(!ValidateProviderAckHead(imm, true, slot, user_ctx))) {
            UBS_VLOG_ERR("socket(%d) drop provider ack: buf_id(%llu) seq(%lu)", raw_socket_,
                         static_cast<unsigned long long>(imm.ubsocket.buffer_offset),
                         static_cast<unsigned long>(imm.ubsocket.seq));
            PROF_END(URMA_LARGE_ACK_PROC, false);
            return;
        }
        if (ubsocket_prof_enabled != 0) {
            const auto trace_time = slot.head->trace_time;
            PROF_RECORD(URMA_FULL_IO_LARGE, ubsocket_get_timeNs() - trace_time, true);
        }
        ReleaseAckHeadBlockRefs(this, slot.head, releaseCredit);
        OnDataAck();
        tx_buf_provider_->ReleaseOnAck(slot);
        NotifyWritable();
        PROF_END(URMA_LARGE_ACK_PROC, true);
        return;
    }
    uintptr_t user_ctx = 0;
    auto *head = ValidateAckSlot(imm, true, user_ctx);
    if (head == nullptr) {
        PROF_END(URMA_LARGE_ACK_PROC, false);
        return;
    }
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) recv resp write_imm(%u:%u) seq(%lu)", raw_socket_,
                   static_cast<unsigned>(imm.ubsocket.opcode), static_cast<unsigned>(imm.ubsocket.buffer_offset),
                   imm.ubsocket.seq);
    if (ubsocket_prof_enabled != 0) {
        /* plain-read: happens-after the user_ctx acquire in ValidateAckSlot */
        const auto trace_time = head->trace_time;
        PROF_RECORD(URMA_FULL_IO_LARGE, ubsocket_get_timeNs() - trace_time, true);
    }
    /* Sentinel = all-inline compose: no block refs to return, the slot release below
     * completes the ack; a real pointer is the large-message refs vector */
    if (user_ctx != URMA_INLINE_USER_CTX_SENTINEL) {
        auto *block_refs_ptr = reinterpret_cast<std::vector<BlockRef> *>(user_ctx);
        /* Only gated (PRE_WRITE) descriptors charged the TX gate; block_ref lengths are exactly that
         * charge. Return it BEFORE NotifyWritable, otherwise a woken writer could see "buffer
         * writable but no credit left" and park spuriously. */
        if (releaseCredit) {
            uint64_t releasedBytes = 0;
            for (auto &block_ref : *block_refs_ptr) {
                releasedBytes += block_ref.length;
            }
            PROF_START(URMA_TX_FC_ACK);
            PROF_START(URMA_TX_FC_ACK_INFLIGHT);
            fc_tx_credit_.ReturnAckedTxCredit(releasedBytes, true);
            PROF_END(URMA_TX_FC_ACK_INFLIGHT, true);
            PROF_END(URMA_TX_FC_ACK, true);
        }
        for (auto &block_ref : *block_refs_ptr) {
            block_ref.block->DecRef();
        }
        delete block_refs_ptr;
    }
    /* Relaxed is enough: this poller thread is the only reader of the in-flight flag;
     * cross-thread ordering with slot reuse is enforced by the ring accounting Release.
     * After Release the slot may be reused by the write thread, so head must not be
     * accessed past this point */
    __atomic_fetch_and(&head->ms_ctx, URMA_MS_CTX_SIZE_MASK, __ATOMIC_RELAXED);
    if (send_buf_ != nullptr && head->message_size > 0) {
        const uint64_t send_offset = reinterpret_cast<uintptr_t>(head) - send_buf_addr_;
        OnDataAck();
        send_buf_->Release(send_offset, head->message_size);
        NotifyWritable(); /* wake blocking writev waiters */
    }
    PROF_END(URMA_LARGE_ACK_PROC, true);
}

void UrmaSocket::HandleWriteInBand(const WriteImmData &imm)
{
    PROF_START(_URMA_IMM_REACH_PROC);
    auto urma_rx_ops = reinterpret_cast<UrmaRxOps *>(rx_.GetRxOps());
    const auto recv_offset = static_cast<uint64_t>(imm.ubsocket.buffer_offset) * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    if (UNLIKELY(recv_offset + sizeof(UrmaCtrlMessage) > conn_buf_size_)) {
        UBS_SLOG_ERR("In-band write immediate points outside the recv buffer, so the message is dropped; verify peer offset encoding. ( "
                     << LogInfo() << ", opcode=" << static_cast<unsigned>(imm.ubsocket.opcode)
                     << ", buffer_offset=" << static_cast<unsigned>(imm.ubsocket.buffer_offset)
                     << ", off_by_bytes=" << static_cast<unsigned long long>(recv_offset) << " )");
        PROF_END(_URMA_IMM_REACH_PROC, false);
        return;
    }
    auto req = reinterpret_cast<UrmaCtrlMessage *>(recv_buf_addr_ + recv_offset);
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) recv req write_imm(%u:%u) seq(%lu)", raw_socket_,
                   static_cast<unsigned>(imm.ubsocket.opcode), static_cast<unsigned>(imm.ubsocket.buffer_offset),
                   static_cast<unsigned long>(req->head.sequence_no));
    auto res = urma_rx_ops->DataReached(this, req->head.sequence_no, imm.data);
    if (LIKELY(res == UBS_OK)) {
        NotifySocketReadable();
    } else if (UNLIKELY(res != UBS_LATER_SEQ && res != UBS_DEFERRED)) {
        UBS_SLOG_ERR("Processing an inline IO control message failed, so readability is not signaled; inspect RxOps error path. ( "
                     << LogInfo() << ", res=" << res << " )");
    }
    PROF_END(_URMA_IMM_REACH_PROC, true);
}

void UrmaSocket::DataReadFinished(uint32_t seq_no)
{
    PROF_START(_URMA_PULL_FINISH_PROC);
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) recv data read finished cr seq(%u)", raw_socket_, seq_no);
    auto rdma_rx_ops = reinterpret_cast<UrmaRxOps *>(rx_.GetRxOps());
    auto res = rdma_rx_ops->DataReadFinished(this, seq_no);
    if (LIKELY(res == UBS_OK)) {
        NotifySocketReadable();
    } else if (UNLIKELY(res != UBS_LATER_SEQ && res != UBS_DEFERRED)) {
        UBS_SLOG_ERR("DataReadFinished handling failed, so readability is not signaled; inspect RxOps completion path. ( "
                     << LogInfo() << ", res=" << res << " )");
    }
    PROF_END(_URMA_PULL_FINISH_PROC, true);
}

void UrmaSocket::HandleWriteInBandAck(const WriteImmData &imm)
{
    PROF_START(URMA_INLINE_ACK_PROC);
    if (TxBufValid()) {
        AckSlot slot = tx_buf_provider_->ResolveAck(imm.ubsocket.buffer_offset);
        uintptr_t user_ctx = 0;
        if (UNLIKELY(!ValidateProviderAckHead(imm, false, slot, user_ctx))) {
            UBS_VLOG_ERR("socket(%d) drop provider inline ack: buf_id(%llu) seq(%lu)", raw_socket_,
                         static_cast<unsigned long long>(imm.ubsocket.buffer_offset),
                         static_cast<unsigned long>(imm.ubsocket.seq));
            PROF_END(URMA_INLINE_ACK_PROC, false);
            return;
        }
        if (ubsocket_prof_enabled != 0) {
            const auto trace_time = slot.head->trace_time;
            PROF_RECORD(URMA_FULL_IO_INLINE, ubsocket_get_timeNs() - trace_time, true);
        }
        __atomic_fetch_and(&slot.head->ms_ctx, URMA_MS_CTX_SIZE_MASK, __ATOMIC_RELAXED);
        if (!InlineCqeReleaseEnabled()) {
            OnDataAck();
        }
        tx_buf_provider_->ReleaseOnAck(slot);
        NotifyWritable();
        PROF_END(URMA_INLINE_ACK_PROC, true);
        return;
    }
    /* inline/ctrl messages carry no block_refs and their in-flight flag is the sentinel
     * value; once validation passes, only the slot is released */
    uintptr_t user_ctx = 0;
    auto *head = ValidateAckSlot(imm, false, user_ctx);
    if (head == nullptr) {
        PROF_END(URMA_INLINE_ACK_PROC, false);
        return;
    }
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) recv resp write_imm(%u:%u) seq(%lu)", raw_socket_,
                   static_cast<unsigned>(imm.ubsocket.opcode), static_cast<unsigned>(imm.ubsocket.buffer_offset),
                   imm.ubsocket.seq);
    if (ubsocket_prof_enabled != 0) {
        /* plain-read: happens-after the user_ctx acquire in ValidateAckSlot */
        const auto trace_time = head->trace_time;
        PROF_RECORD(URMA_FULL_IO_INLINE, ubsocket_get_timeNs() - trace_time, true);
    }
    /* Relaxed is enough: this poller thread is the only reader of the in-flight flag;
     * cross-thread ordering with slot reuse is enforced by the ring accounting Release.
     * After Release the slot may be reused by the write thread, so head must not be
     * accessed past this point */
    __atomic_fetch_and(&head->ms_ctx, URMA_MS_CTX_SIZE_MASK, __ATOMIC_RELAXED);
    if (send_buf_ != nullptr && head->message_size > 0) {
        const uint64_t send_offset = reinterpret_cast<uintptr_t>(head) - send_buf_addr_;
        OnDataAck();
        send_buf_->Release(send_offset, head->message_size);
        NotifyWritable(); /* wake blocking writev waiters */
    }
    PROF_END(URMA_INLINE_ACK_PROC, true);
}

void UrmaSocket::HandleInlineSendCompletion(uint32_t buf_id) noexcept
{
    PROF_START(URMA_INLINE_CQE_RELEASE);
    if (UNLIKELY(!TxBufValid())) {
        PROF_END(URMA_INLINE_CQE_RELEASE, false);
        return;
    }
    AckSlot slot = tx_buf_provider_->ResolveAck(buf_id);
    if (UNLIKELY(slot.head == nullptr)) {
        UBS_VLOG_WARN("socket(%d) drop inline send cqe for unknown buf_id(%u)", raw_socket_, buf_id);
        PROF_END(URMA_INLINE_CQE_RELEASE, false);
        return;
    }
    if (ubsocket_prof_enabled != 0) {
        /* SEND completion means the conn-buf page is no longer referenced by the hardware. */
        PROF_RECORD(URMA_FULL_IO_INLINE, ubsocket_get_timeNs() - slot.head->trace_time, true);
    }
    tx_buf_provider_->ReleaseOnAck(slot);
    NotifyWritable();
    PROF_END(URMA_INLINE_CQE_RELEASE, true);
}

void UrmaSocket::ReleaseInlineSendBuf(uint32_t buf_id) noexcept
{
    if (UNLIKELY(!TxBufValid())) {
        return;
    }
    tx_buf_provider_->Release(buf_id, 0);
}

void UrmaSocket::CaptureServerPeerAddrId() noexcept
{
    const int savedErrno = errno;
    sockaddr_in peer{};
    socklen_t length = sizeof(peer);
    auto *address = static_cast<sockaddr *>(static_cast<void *>(&peer));
    if (LibcApi::getpeername(Fd(), address, &length) == 0 && length == sizeof(peer)) {
        SetPeerAddrId(SocketConnHelper::PackSockAddrToId(address));
    }
    errno = savedErrno;
}

std::string UrmaSocket::GetStatPeerIp() const noexcept
{
    const auto ip = static_cast<uint32_t>(GetPeerAddrId() >> 16);
    if (ip == 0) {
        return {};
    }

    in_addr address{};
    address.s_addr = htonl(ip);
    char peerIp[INET_ADDRSTRLEN];
    const char *text = inet_ntop(AF_INET, &address, peerIp, sizeof(peerIp));
    if (text == nullptr) {
        return {};
    }

    try {
        return std::string(text);
    } catch (const std::bad_alloc &) {
        return {};
    }
}

Result UrmaSocket::ExchangeSocketResources(bool send_first, ConnRole role)
{
    Result ret = DoExchangeSocketResources(send_first);
    if (ret == UBS_OK) {
        if (role == ConnRole::kServer) {
            CaptureServerPeerAddrId();
        }
        /* dup3 之后 libc 再也问不到地址：趁真实 fd 还在，先把本地/对端地址存进 socket */
        CaptureSockAddress();
        if (UrmaBackend::Instance().DropTcpRetainFd(raw_socket_)) {
            SetSocketFlags(URMA_SOCKET_MASK_TCP_DUPED);
        }
        return ret;
    }

    if (DegradeEnable()) {
        ret |= UBS_DEGRADABLE_MASK;
    }
    return ret;
}

Result UrmaSocket::DoExchangeSocketResources(bool send_first)
{
    Result ack_ret = UBS_OK;
    Result peer_ret = UBS_OK;
    const auto local_mode = ResolveConnBufModeOnce();
    bool legacy_peer = false;
    urma_target_seg_t *local_seg;
    uintptr_t local_recv_addr = 0;
    auto allocator = UrmaBackend::Instance().GetAllocator();
    struct UrmaSockSegExInfo {
        UrmaSockExInfo ex{};
        IdentifyNode node;
        uint32_t uasid;
        uintptr_t pool_start_addr;
        urma_seg_t seg{};
    } local, peer;

    ack_ret = CreateUrmaResources();
    if (ack_ret != UBS_OK) {
        goto CLEAN_URMA_RESOURCE;
    }

    local.ex.my_send_buf.buf = send_buf_addr_;
    local.ex.my_send_buf.size = send_buf_addr_ != 0 ? conn_buf_size_ : 0;
    local_recv_addr = LocalRecvBufAddr();
    local.ex.my_recv_buf.buf = local_recv_addr;
    local.ex.my_recv_buf.size = conn_buf_size_;
    local.ex.raw_jetty_id = jetty_->RawJettyId();
    // token交换需要安全通道，当前需约束在安全网络下
    local.ex.jetty_token = jetty_->Token();
    local.ex.ctrl_raw_jetty_id = SharedCtrlRawJettyId();
    local.ex.ctrl_jetty_token = SharedCtrlJettyToken();
    local.ex.conn_buf_mode = static_cast<uint8_t>(local_mode);
    local.ex.exchange_version = URMA_EXCHANGE_VERSION;
    local.ex.conn_buf_caps = local_mode == ConnBufMode::SHARED_CONN_BUF ?
                                 (UBS_CONN_BUF_CAP_SHARED | UBS_CONN_BUF_CAP_INLINE_CQE_RELEASE) :
                                 0;
    /* will be used to stamp into WRITE_IMM.ubsocket.fd for routing */
    local.ex.local_fd = static_cast<uint32_t>(raw_socket_);
    /* will be used to stamp into WRITE_IMM.ubsocket.gen for routing */
    local.ex.local_gen = SockGeneration();
    {
        auto &timePage = UrmaBackend::Instance().GetTimePage();
        local.ex.time_page_addr = timePage.Enabled() ? timePage.BaseAddr() : 0;
        local.ex.local_time_ns = ubsocket_get_timeNs();
    }
    local.node = context_->GetLocalIdentifyNode();
    local.uasid = context_->Handle()->uasid;
    local.pool_start_addr = allocator->get_local_start_addr();
    local_seg = allocator->get_local_target_seg(context_, local_recv_addr);
    if (local.pool_start_addr == 0 || local_seg == nullptr) {
        UBS_SLOG_ERR("Local pool address or target segment lookup failed, so control-plane exchange falls back to TCP; verify memory registration. ( "
                     << LogInfo() << ", pool_start_addr=0x" << std::hex << local.pool_start_addr
                     << ", recv_buf_addr=0x" << local_recv_addr << std::dec << " )");
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }
    UBS_VLOG_TRACE(
        "send buf(0x%lx, %u) recv buf(0x%lx, %u) jetty-id(eid=(%lx:%lx), uasid=%u, id=%u) "
        "seg(start_ptr=0x%lx, seg(va=0x%lx, len=%lu, attr=%x, token_id=%u), user_ctx=0x%lx, mva=0x%lx, token_id=%p",
        0ul, 0u, local_recv_addr, conn_buf_size_, local.ex.raw_jetty_id.eid.in6.subnet_prefix,
        local.ex.raw_jetty_id.eid.in6.interface_id, local.ex.raw_jetty_id.uasid, local.ex.raw_jetty_id.id,
        local.pool_start_addr, local_seg->seg.ubva.va, local_seg->seg.len, local_seg->seg.attr, local_seg->seg.token_id,
        local_seg->user_ctx, local_seg->mva, local_seg->token_id);
    local.seg = local_seg->seg;
    local.ex.seg_token = local_seg->seg.token_id;

    /* jetty 建好即预挂空 recv WR：对端 import 本端 jetty 后随时可能发首包。
     * 原先在 exchange 收尾（收到对端 ack）才挂，高并发建链风暴下本端收尾被拖慢超过 RNR 重试窗口时，
     * 对端首包无 recv WR 可用 → status=10(RNR耗尽) → context 熔断 300s → 全量降级 TCP */
    if (jetty_->IsDedicated()) {
        PostEmptyRecvWorkerRecords(local_seg, CalcJfrDepth());
    }

    if (send_first) {
        if (SocketConnHelper::SendSocketData(raw_socket_, &local, sizeof(local), CONTROL_PLANE_TIMEOUT_MS) !=
            sizeof(local)) {
            UBS_SLOG_ERR("Control-plane exchange failed to send local seg info, so setup falls back to TCP; check TCP control channel. ( "
                         << LogInfo() << ", expected_bytes=" << sizeof(local) << " )");
            ack_ret = UBS_TCP_EXCHANGE;
            goto CLEAN_URMA_RESOURCE;
        }
    }

    if (SocketConnHelper::RecvSocketData(raw_socket_, &peer, sizeof(peer), CONTROL_PLANE_TIMEOUT_MS) != sizeof(peer)) {
        UBS_SLOG_ERR("Control-plane exchange failed to receive peer seg info, so setup falls back to TCP; check TCP control channel. ( "
                     << LogInfo() << ", expected_bytes=" << sizeof(peer) << " )");
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }

    /* Version 0 is the pre-conn-buf exchange frame: dedicate mode only. Shared conn-buf
     * requires the versioned frame carrying the shared capability bit. */
    legacy_peer = peer.ex.exchange_version == 0;
    if (UNLIKELY(!legacy_peer && peer.ex.exchange_version != URMA_EXCHANGE_VERSION)) {
        UBS_SLOG_ERR("UrmaSocket: exchange version mismatch, local("
                     << URMA_EXCHANGE_VERSION << ") peer(" << peer.ex.exchange_version << "), fd=" << raw_socket_);
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }
    if (UNLIKELY(legacy_peer && local_mode == ConnBufMode::SHARED_CONN_BUF)) {
        UBS_SLOG_ERR("UrmaSocket: legacy peer cannot run shared conn-buf, fd=" << raw_socket_);
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }
    if (UNLIKELY((peer.ex.conn_buf_caps & UBS_CONN_BUF_CAP_SHARED) !=
                 (local.ex.conn_buf_caps & UBS_CONN_BUF_CAP_SHARED))) {
        UBS_SLOG_ERR("UrmaSocket: conn-buf capability mismatch, local("
                     << local.ex.conn_buf_caps << ") peer(" << peer.ex.conn_buf_caps << "), fd=" << raw_socket_);
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }
    if (UNLIKELY(peer.ex.conn_buf_mode != local.ex.conn_buf_mode)) {
        UBS_SLOG_ERR("UrmaSocket: conn-buf mode mismatch, local("
                     << static_cast<unsigned>(local.ex.conn_buf_mode) << ") peer("
                     << static_cast<unsigned>(peer.ex.conn_buf_mode) << "), fd=" << raw_socket_);
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }
    if (UNLIKELY(jetty_->ImportRemoteJetty(context_, peer.ex.raw_jetty_id, peer.ex.jetty_token, UrmaJettyRole::DATA) !=
                 UBS_OK)) {
        UBS_SLOG_ERR("Importing the remote jetty during exchange failed, so setup falls back to TCP; verify peer jetty id and token. ( "
                     << LogInfo() << " )");
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }
    if (!jetty_->IsDedicated() &&
        UNLIKELY(jetty_->ImportRemoteJetty(context_, peer.ex.ctrl_raw_jetty_id, peer.ex.ctrl_jetty_token,
                                           UrmaJettyRole::CTRL) != UBS_OK)) {
        UBS_VLOG_ERR("UrmaSocket import remote ctrl jetty failed, fd(%d)", raw_socket_);
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }
    BindPeerInfo(peer.ex);
    SetPeerPid(peer.node.pid);

    local_ctrl_target_seg_ = local_seg;

    if (!send_first) {
        if (SocketConnHelper::SendSocketData(raw_socket_, &local, sizeof(local), CONTROL_PLANE_TIMEOUT_MS) !=
            sizeof(local)) {
            UBS_SLOG_ERR("Control-plane exchange failed to send local seg info, so setup falls back to TCP; check TCP control channel. ( "
                         << LogInfo() << ", expected_bytes=" << sizeof(local) << " )");
            ack_ret = UBS_TCP_EXCHANGE;
            goto CLEAN_URMA_RESOURCE;
        }
    }

    if (SocketConnHelper::SendSocketData(raw_socket_, &ack_ret, sizeof(ack_ret), CONTROL_PLANE_TIMEOUT_MS) !=
        sizeof(ack_ret)) {
        UBS_SLOG_ERR("Control-plane exchange failed to send ack result, so setup falls back to TCP; check TCP control channel. ( "
                     << LogInfo() << ", expected_bytes=" << sizeof(ack_ret) << " )");
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }
    if (SocketConnHelper::RecvSocketData(raw_socket_, &peer_ret, sizeof(peer_ret), CONTROL_PLANE_TIMEOUT_MS) !=
        sizeof(peer_ret)) {
        UBS_SLOG_ERR("Control-plane exchange failed to receive peer ack result, so setup falls back to TCP; check TCP control channel. ( "
                     << LogInfo() << ", expected_bytes=" << sizeof(peer_ret) << " )");
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }

    SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    UBS_VLOG_TRACE("urma socket exchange socket result success, peer buf=(0x%lx:0x%lx), local buf=(0x%lx:0x%lx)",
                   peer.ex.my_send_buf.buf, peer.ex.my_recv_buf.buf, local.ex.my_send_buf.buf,
                   local.ex.my_recv_buf.buf);
    return UBS_OK;

CLEAN_URMA_RESOURCE:
    DestroyUrmaResources();

    return ack_ret;
}

void UrmaSocket::PostEmptyRecvWorkerRecords(urma_target_seg_t *seg, uint32_t count) noexcept
{
    seg = (seg != nullptr) ? seg : local_ctrl_target_seg_;
    if (UNLIKELY(seg == nullptr)) {
        UBS_SLOG_ERR("Cannot post empty recv WRs because the target segment is null, so early recv posting is skipped; complete seg setup first. ( "
                     << LogInfo() << " )");
        return;
    }
    urma_sge_t sge = {};
    sge.addr = 0;
    sge.len = 0;
    sge.tseg = seg;
    sge.user_tseg = nullptr;

    urma_jfr_wr_t wr = {};
    wr.src.sge = &sge;
    wr.src.num_sge = 1;
    wr.user_ctx = ReceiverCRContext(0).value;
    wr.next = nullptr;

    urma_jfr_wr_t *bad_wr = nullptr;
    for (auto i = 0U; i < count; i++) {
        if (jetty_->PostRecvWr(&wr, &bad_wr) != URMA_SUCCESS) {
            UBS_SLOG_ERR("[URMA_API] PostRecvWr for WRITE_IMM failed, so the JFR depth may be short; inspect URMA API errors and jetty state. ( "
                         << LogInfo() << ", index=" << i << " )");
        }
    }
}

/* ==================== 全异步 server 建链专用注入方法（无 friend 通道） ==================== */

Result UrmaSocket::BuildLocalSegExInfo(UrmaSockSegExInfo &local) noexcept
{
    if (UNLIKELY(context_ == nullptr || jetty_ == nullptr)) {
        UBS_SLOG_ERR("BuildLocalSegExInfo called before context or jetty exists, so async seg publish aborts; create URMA resources first. ( "
                     << LogInfo() << " )");
        return UBS_ERROR;
    }

    auto allocator = UrmaBackend::Instance().GetAllocator();
    local.ex.my_send_buf.buf = send_buf_addr_;
    local.ex.my_send_buf.size = send_buf_addr_ != 0 ? conn_buf_size_ : 0;
    const uintptr_t local_recv_addr = LocalRecvBufAddr();
    local.ex.my_recv_buf.buf = local_recv_addr;
    local.ex.my_recv_buf.size = conn_buf_size_;
    local.ex.raw_jetty_id = jetty_->RawJettyId();
    /* token 交换需要安全通道，当前需约束在安全网络下 */
    local.ex.jetty_token = jetty_->Token();
    local.ex.ctrl_raw_jetty_id = SharedCtrlRawJettyId();
    local.ex.ctrl_jetty_token = SharedCtrlJettyToken();
    const auto local_mode = ResolveConnBufModeOnce();
    local.ex.conn_buf_mode = static_cast<uint8_t>(local_mode);
    local.ex.exchange_version = URMA_EXCHANGE_VERSION;
    local.ex.conn_buf_caps = local_mode == ConnBufMode::SHARED_CONN_BUF ?
                                 (UBS_CONN_BUF_CAP_SHARED | UBS_CONN_BUF_CAP_INLINE_CQE_RELEASE) :
                                 0;
    local.ex.local_fd = static_cast<uint32_t>(raw_socket_);
    /* fd 世代全量值通告对端: 对端盖进 WRITE_IMM.ubsocket.gen 供池化接收 CQE 世代校验 */
    local.ex.local_gen = SockGeneration();
    {
        auto &timePage = UrmaBackend::Instance().GetTimePage();
        local.ex.time_page_addr = timePage.Enabled() ? timePage.BaseAddr() : 0;
        local.ex.local_time_ns = ubsocket_get_timeNs();
    }
    local.node = context_->GetLocalIdentifyNode();
    local.uasid = context_->Handle()->uasid;
    local.pool_start_addr = allocator->get_local_start_addr();
    urma_target_seg_t *local_seg = allocator->get_local_target_seg(context_, local_recv_addr);
    if (UNLIKELY(local.pool_start_addr == 0 || local_seg == nullptr)) {
        UBS_SLOG_ERR("BuildLocalSegExInfo could not resolve pool or local segment, so async connect falls back to TCP exchange; verify registration. ( "
                     << LogInfo() << ", pool_start_addr=0x" << std::hex << local.pool_start_addr << std::dec << " )");
        return UBS_TCP_EXCHANGE;
    }
    local.seg = local_seg->seg;
    local.ex.seg_token = local_seg->seg.token_id;
    local_ctrl_target_seg_ = local_seg; /* 供 ImportPeerSegments 绑定收包 sge 使用 */
    return UBS_OK;
}

Result UrmaSocket::ImportPeerSegments(const UrmaSockSegExInfo &peer) noexcept
{
    if (UNLIKELY(jetty_ == nullptr)) {
        UBS_SLOG_ERR("ImportPeerSegments called before jetty exists, so peer import aborts; create jetty before importing peer. ( "
                     << LogInfo() << " )");
        return UBS_ERROR;
    }

    /* Peer fd is known from the exchange blob before jetty import; stamp it with pid so fail-path LogInfo
     * (and subsequent DegradeToTcp) does not print peer_fd=0 after SetPeerPid alone. BindPeerInfo still
     * re-stamps Socket + jetty peer identity on the success path. */
    SetPeerFd(peer.ex.local_fd);
    SetPeerPid(peer.node.pid);
    auto allocator = UrmaBackend::Instance().GetAllocator();
    const auto local_mode = ResolveConnBufModeOnce();
    const bool legacy_peer = peer.ex.exchange_version == 0;
    if (UNLIKELY(!legacy_peer && peer.ex.exchange_version != URMA_EXCHANGE_VERSION)) {
        UBS_SLOG_ERR("UrmaSocket: exchange version mismatch, local("
                     << URMA_EXCHANGE_VERSION << ") peer(" << peer.ex.exchange_version << "), fd=" << raw_socket_);
        return UBS_TCP_EXCHANGE;
    }
    if (UNLIKELY(legacy_peer && local_mode == ConnBufMode::SHARED_CONN_BUF)) {
        UBS_SLOG_ERR("UrmaSocket: legacy peer cannot run shared conn-buf, fd=" << raw_socket_);
        return UBS_TCP_EXCHANGE;
    }
    const uint32_t local_caps = local_mode == ConnBufMode::SHARED_CONN_BUF ? UBS_CONN_BUF_CAP_SHARED : 0;
    if (UNLIKELY((peer.ex.conn_buf_caps & UBS_CONN_BUF_CAP_SHARED) != (local_caps & UBS_CONN_BUF_CAP_SHARED))) {
        UBS_SLOG_ERR("UrmaSocket: conn-buf capability mismatch, local("
                     << local_caps << ") peer(" << peer.ex.conn_buf_caps << "), fd=" << raw_socket_);
        return UBS_TCP_EXCHANGE;
    }
    if (UNLIKELY(peer.ex.conn_buf_mode != static_cast<uint8_t>(local_mode))) {
        UBS_SLOG_ERR("UrmaSocket: conn-buf mode mismatch, local(" << static_cast<unsigned>(local_mode) << ") peer("
                                                                  << static_cast<unsigned>(peer.ex.conn_buf_mode)
                                                                  << "), fd=" << raw_socket_);
        return UBS_TCP_EXCHANGE;
    }
    if (UNLIKELY(jetty_->ImportRemoteJetty(context_, peer.ex.raw_jetty_id, peer.ex.jetty_token, UrmaJettyRole::DATA) !=
                 UBS_OK)) {
        UBS_SLOG_ERR("Importing remote jetty on async path failed, so connect falls back to TCP exchange; verify peer jetty id and token. ( "
                     << LogInfo() << " )");
        return UBS_TCP_EXCHANGE;
    }
    if (!jetty_->IsDedicated() &&
        UNLIKELY(jetty_->ImportRemoteJetty(context_, peer.ex.ctrl_raw_jetty_id, peer.ex.ctrl_jetty_token,
                                           UrmaJettyRole::CTRL) != UBS_OK)) {
        UBS_SLOG_ERR("UrmaSocket: import remote ctrl jetty failed, fd=" << raw_socket_);
        return UBS_TCP_EXCHANGE;
    }

    local_ctrl_target_seg_ = (local_ctrl_target_seg_ != nullptr) ?
                                 local_ctrl_target_seg_ :
                                 allocator->get_local_target_seg(context_, LocalRecvBufAddr());
    if (jetty_->IsDedicated() && local_ctrl_target_seg_ != nullptr) {
        /* 异步路径: 预投深度见 DoExchangeSocketResources 处注释 */
        PostEmptyRecvWorkerRecords(local_ctrl_target_seg_, CalcJfrDepth());
    }
    return UBS_OK;
}

void UrmaSocket::BindPeerInfo(const UrmaSockExInfo &ex) noexcept
{
    std::lock_guard<std::mutex> guard(ctrl_mutex_);
    rmt_recv_buf_addr_ = ex.my_recv_buf.buf;
    remote_user_tseg.token_id = ex.seg_token;
    remote_user_tseg.token_value.token = ex.seg_token;
    peer_time_page_addr_ = static_cast<uintptr_t>(ex.time_page_addr);
    time_offset_ns_ = (ex.time_page_addr != 0) ?
                          static_cast<int64_t>(ex.local_time_ns) - static_cast<int64_t>(ubsocket_get_timeNs()) :
                          0;
    peer_conn_buf_caps_ = ex.conn_buf_caps;
    /* Socket::LogInfo peer_fd/peer_pid pair; jetty peer fd is also stamped for shared-jfr imm routing. */
    SetPeerFd(ex.local_fd);
    if (jetty_ != nullptr) {
        /* both dedicated and shared jetties stamp the peer identity into imm posts: the receiver
         * routes shared-jfr imm CQEs by imm.ubsocket.fd and drops fd-less ones (urma_backend.cpp) */
        jetty_->SetPeerFd(ex.local_fd);
        jetty_->SetPeerGen(ex.local_gen);
    }
}

void UrmaSocket::CommitRemotePeer(const UrmaSockSegExInfo &peer) noexcept
{
    SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
}

int UrmaSocket::ReadPeerTime() noexcept
{
    auto &timePage = UrmaBackend::Instance().GetTimePage();
    if (UNLIKELY(!timePage.Enabled() || peer_time_page_addr_ == 0 || jetty_ == nullptr || context_ == nullptr)) {
        return -ENOTSUP;
    }
    if (time_read_inflight_.exchange(true, std::memory_order_acq_rel)) {
        return -EBUSY;
    }

    const int slot = timePage.AllocSlot();
    if (UNLIKELY(slot < 0)) {
        time_read_inflight_.store(false, std::memory_order_release);
        return -ENOSPC;
    }
    urma_target_seg_t *localSeg = timePage.Seg(context_->Id());
    if (UNLIKELY(localSeg == nullptr)) {
        timePage.FreeSlot(static_cast<uint32_t>(slot));
        time_read_inflight_.store(false, std::memory_order_release);
        return -ENOTSUP;
    }

    urma_sge_t src{};
    src.addr = peer_time_page_addr_;
    src.len = sizeof(uint64_t);
    src.tseg = nullptr;
    src.user_tseg = &remote_user_tseg;

    urma_sge_t dst{};
    dst.addr = timePage.SlotAddr(static_cast<uint32_t>(slot));
    dst.len = sizeof(uint64_t);
    dst.tseg = localSeg;
    dst.user_tseg = nullptr;

    urma_jfs_wr_t wr{};
    wr.opcode = URMA_OPC_READ;
    wr.user_ctx = SenderCRContext(TIME_PAGE_READ, static_cast<uint64_t>(slot), raw_socket_, CqeGeneration()).value;
    wr.flag.bs.complete_enable = 1;
    wr.flag.bs.inline_flag = 0;
    wr.rw.src = {.sge = &src, .num_sge = 1};
    wr.rw.dst = {.sge = &dst, .num_sge = 1};
    wr.next = nullptr;

    urma_jfs_wr_t *badWr = nullptr;
    auto ret = jetty_->PostSendWr(&wr, &badWr);
    if (UNLIKELY(ret != URMA_SUCCESS)) {
        const int postErr = UrmaErrnoConverter::Convert(ret, UrmaApiGroup::UAG_DATA_PATH);
        timePage.FreeSlot(static_cast<uint32_t>(slot));
        time_read_inflight_.store(false, std::memory_order_release);
        return postErr > 0 ? -postErr : -EIO;
    }
    return 0;
}

uint64_t UrmaSocket::ComputePeerTimeStaleness(uint64_t peerTimeNs) const noexcept
{
    /* All terms are nanoseconds; the result is the staleness in nanoseconds. */
    const int64_t localNow = static_cast<int64_t>(ubsocket_get_timeNs());
    const int64_t staleness = localNow + time_offset_ns_ - static_cast<int64_t>(peerTimeNs);
    return staleness > 0 ? static_cast<uint64_t>(staleness) : 0U;
}

void UrmaSocket::FinishPeerTimeRead() noexcept
{
    time_read_inflight_.store(false, std::memory_order_release);
}

} // namespace urma
} // namespace ubs
} // namespace ock
