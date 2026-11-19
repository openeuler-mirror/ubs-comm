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

#include <errno.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <utility>

#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_defines.h"
#include "core/ubsocket_socket_helper.h"
#include "under_api/dl_libc_api.h"
#include "under_api/urma/dl_urma_api.h"
#include "jetty/urma_jetty_abstract.h"
#include "urma_backend.h"
#include "urma_data_rx_ops.h"
#include "urma_data_tx_ops.h"
#include "urma_resource_reaper.h"
#include "urma_setting.h"
#include "urma_socket.h"
#include "urma_socket_seg_ex.h"

namespace ock {
namespace ubs {
namespace urma {

/* fd 世代号表(per-fd epoch): 按 fd 索引, 仅同一 fd 被复用(重新构造 UrmaSocket)时自增,
 * 低 8 位随 user_ctx 盖章 (SenderCRContext.gen), fd 复用后新旧 socket 世代不同,
 * CQE 分发时比对即可识别并丢弃上一连接的晚到 CQE。
 * 误放行需要同一 fd 在晚到 CQE 存活窗口内被复用 256 次, 实际不可达; 表容量与
 * ArraySet<Socket>::FD_CAPACITY_HARD_LIMIT 对齐, 支持 fd 范围内索引一一对应,
 * 不存在不同 fd 互相污染世代的问题(全局计数方案在连接风暴下 256 次构造即回绕)。
 * 注意: fd >= kFdEpochTableSize 时 & 掩码会别名到另一 fd 的表项, 当前 ArraySet
 * 硬上限(65536)保证这类 fd 无法注册, 若未来放宽上限须同步扩表 */
static constexpr uint32_t kFdEpochTableSize = 65536;
static std::atomic<uint16_t> g_fd_cqe_epochs[kFdEpochTableSize];

UrmaSocket::UrmaSocket(int fd) noexcept
    : SocketBase(fd, SocketType::SOCK_TYPE_URMA),
      cqe_generation_((fd >= 0) ? g_fd_cqe_epochs[static_cast<uint32_t>(fd) & (kFdEpochTableSize - 1)].fetch_add(
                                      1, std::memory_order_relaxed) :
                                  0)
{
    empty_recv_sge_.addr = 0;
    empty_recv_sge_.len = 0;
    empty_recv_sge_.tseg = nullptr;
    empty_recv_sge_.user_tseg = nullptr;

    empty_recv_wr_.src.sge = &empty_recv_sge_;
    empty_recv_wr_.src.num_sge = 1;
    empty_recv_wr_.user_ctx = SenderCRContext{CTRL_DATA_RECEiVE, 0, fd, CqeGeneration()}.value;
    empty_recv_wr_.next = nullptr;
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
            UBS_SLOG_ERR("UrmaSocket: alive_Info_ alloc failed, fd=" << raw_socket_);
            return UBS_MALLOC_FAILED;
        }
    }
    /* send/recv buffers are allocated in InitBufs() after Negotiate determines the agreed size */
    return UBS_OK;
}

Result UrmaSocket::InitBufs(uint32_t send_kb, uint32_t recv_kb) noexcept
{
    if (send_buf_ != nullptr) {
        return UBS_OK; /* already allocated */
    }
    send_buf_size_ = send_kb * 1024;
    recv_buf_size_ = recv_kb * 1024;
    /* wire buffer_offset is a 16-bit field in alloc-unit slots: cap each ring to the addressable range */
    const uint64_t max_ring_bytes = (1ULL << 16) * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    if (send_buf_size_ > max_ring_bytes || recv_buf_size_ > max_ring_bytes) {
        UBS_SLOG_ERR("UrmaSocket: buffer size ("
                     << send_buf_size_ << "/" << recv_buf_size_ << ") exceeds wire offset addressing limit "
                     << max_ring_bytes << " bytes (16bit x alloc_unit=" << UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT
                     << ")");
        return UBS_ERROR;
    }

    auto buffer = UrmaBackend::Instance().GetAllocator()->direct_allocate(recv_buf_size_ + send_buf_size_);
    if (UNLIKELY(buffer == nullptr)) {
        UBS_SLOG_ERR("UrmaSocket: malloc buf failed, fd=" << raw_socket_);
        send_buf_addr_ = 0;
        recv_buf_addr_ = 0;
        return UBS_MALLOC_FAILED;
    }
    recv_buf_addr_ = reinterpret_cast<uintptr_t>(buffer);
    send_buf_addr_ = recv_buf_addr_ + recv_buf_size_;

    UrmaSockBuf *base_ring_buf = new (std::nothrow) UrmaSockRingBuf(send_buf_size_);
    if (UNLIKELY(base_ring_buf == nullptr)) {
        UBS_SLOG_ERR("UrmaSocket: ringbuf alloc failed, fd=" << raw_socket_);
        UrmaBackend::Instance().GetAllocator()->direct_release(buffer);
        send_buf_addr_ = 0;
        recv_buf_addr_ = 0;
        return UBS_MALLOC_FAILED;
    }

    send_buf_ = new (std::nothrow) UrmaSockContinuousBuf(base_ring_buf, send_buf_addr_);
    if (UNLIKELY(send_buf_ == nullptr)) {
        UBS_SLOG_ERR("UrmaSocket: ringbuf alloc failed, fd=" << raw_socket_);
        delete base_ring_buf;
        UrmaBackend::Instance().GetAllocator()->direct_release(buffer);
        send_buf_addr_ = 0;
        recv_buf_addr_ = 0;
        return UBS_MALLOC_FAILED;
    }

    return UBS_OK;
}

void UrmaSocket::UnInitialize() noexcept
{
    /* Connection teardown: disconnect fallback releases pending block_refs (acks never
     * arrive on an abnormal disconnect). Must run BEFORE DeferDestroyUrmaResources()
     * detaches send_buf_, otherwise the fallback never executes; MarkFdRetired
     * (PostCloseToPeer) has already quiesced the poller, so this walk races with
     * nothing. */
    ReleasePendingTxMsgs();
    /* 重量级传输资源销毁(detach + reaper)不在此线程同步执行：server 侧析构常发生在 brpc
     * worker 线程上，同步 delete jetty/jfr/jfs 会长时间占住 worker，饿死 epoll/读线程。 */
    DeferDestroyUrmaResources();
    alive_Info_ = nullptr;

    if (event_fd_ >= 0) {
        close(event_fd_);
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
    jfc_ = nullptr;
    local_ctrl_target_seg_ = nullptr;

    if (include_io_buffers) {
        res.send_buf = std::move(send_buf_);
        send_buf_ = nullptr;
        res.buffer = reinterpret_cast<void *>(recv_buf_addr_);
        recv_buf_addr_ = 0;
        send_buf_addr_ = 0;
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
    res.send_buf = nullptr;
    res.context = nullptr;
    if (res.buffer != nullptr && res.allocator != nullptr) {
        res.allocator->direct_release(res.buffer);
    }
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
    locally_closed_.store(true, std::memory_order_release);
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
    if (!IsBindRemote() || jetty_ == nullptr || send_buf_ == nullptr ||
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
        UBS_SLOG_ERR("[URMA_API] UrmaSocket(" << raw_socket_
                                              << "): post ctrl notification send_imm failed, ret=" << urma_ret);
        return UBS_ERROR;
    }
    return UBS_OK;
}

bool UrmaSocket::PostCloseToPeer(int timeout_ms) noexcept
{
    /* uninit 路径不经过 OnLocalClose；此处幂等标记，覆盖 ReleaseAll 前后残留的 CQE */
    UrmaBackend::Instance().MarkFdRetired(raw_socket_);

    /* 跳过条件: 未建链 / jetty 无效 / 对端已关 (幂等) / 连接已 reset (对端不可达,
     * drain 空等无意义, post 必失败) / 无发送缓冲 */
    if (!IsBindRemote() || jetty_ == nullptr || IsPeerClosed() || IsPeerReset() || send_buf_ == nullptr) {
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
        UBS_VLOG_WARN("UrmaSocket(%d): abortive close (SO_LINGER {1,0}), skip posting CLOSE", raw_socket_);
        return false;
    } else {
        drain_ms = LingerToDrainTimeoutMs(linger_);
    }

    /*
     * 有序关闭: 限时排空在途占用 (所有已发数据被对端 POST_WRITE/WRITE_IN_BAND_ACK 释放后
     * 再 post CLOSE)。超时兜底保证 close 不会无限阻塞。
     */
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(drain_ms);
    if (drain_ms > 0 && send_buf_->Used() > 0) {
        while (send_buf_->Used() > 0) {
            if (std::chrono::steady_clock::now() >= deadline) {
                UBS_VLOG_WARN("UrmaSocket(%d): PostCloseToPeer drain timeout after %ums, remaining used %lu bytes, "
                              "post CLOSE anyway",
                              raw_socket_, drain_ms, send_buf_->Used());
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
                UBS_VLOG_WARN("UrmaSocket(%d): PostCloseToPeer CLOSE-CQE wait timeout after %ums, "
                              "socket held until CQE or sweep",
                              raw_socket_, drain_ms);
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
        if (jetty_ == nullptr || send_buf_ == nullptr) { /* 传输资源已销毁视作断链 */
            errno = ENOTCONN;
            return -1;
        }
        /* 先关门再 post: 与并发 writev 竞争时尽早阻断新数据  */
        MergeLocalCloseState(LocalCloseState::SHUT_WR);
        if (PostShutdownWriteToPeer() != UBS_OK) {
            /* best-effort: 半关闭本端语义已生效, 通知失败仅记录 */
            UBS_SLOG_ERR("[URMA_API] UrmaSocket(" << raw_socket_
                                                  << "): post SHUTDOWN failed, half-close is local-only");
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

Result UrmaSocket::CreateUrmaResources()
{
    if (context_ == nullptr) {
        UBS_SLOG_ERR("UrmaSocket: GetUrmaContext failed, fd=" << raw_socket_);
        return UBS_ERROR;
    }

    auto ret = UrmaBackend::Instance().GetPollerSet()->SelectJfc(context_, jfc_);
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("UrmaSocket: SelectPoller failed, fd=" << raw_socket_);
        return ret;
    }
    auto jetty_pool = UrmaBackend::Instance().GetJettyPool();
    if (UNLIKELY(jetty_pool == nullptr)) {
        UBS_SLOG_ERR("UrmaSocket: jetty pool not ready, fd=" << raw_socket_);
        return UBS_ERROR;
    }

    /* the trans mode and tp type are negotiated per connection, so pass them on every call */
    UrmaJettyOptions jetty_options;
    jetty_options.transport_mode = GetUrmaTransMode();
    jetty_options.tp_type = GetUrmaTpType();
    jetty_options.link_priority = (UrmaSetting::UBS_LINK_PRIORITY == UBSOCKET_LINK_PRIORITY_NOT_SET) ?
                                   UINT8_MAX :
                                   static_cast<uint8_t>(UrmaSetting::UBS_LINK_PRIORITY);

    ret = jetty_pool->AcquireJetty(jfc_, jetty_options, jetty_);
    if (ret != UBS_OK) {
        UBS_SLOG_ERR("UrmaSocket: create jetty from pool failed, fd=" << raw_socket_);
        return ret;
    }

    UBS_SLOG_DEBUG("UrmaSocket: resources created, fd=" << raw_socket_);
    return UBS_OK;
}

UrmaRxOps *UrmaSocket::GetUrmaRxOps() noexcept
{
    return reinterpret_cast<UrmaRxOps *>(rx_.GetRxOps());
}

void UrmaSocket::DestroyUrmaResources()
{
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

bool UrmaSocket::CanKeepAlive() noexcept
{
    return IsBindRemote() && !IsPeerClosed() && !IsPeerReset() && !locally_closed_.load(std::memory_order_acquire);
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
            UBS_SLOG_ERR("UrmaSocket: poll unknown imm ubsocket opcode: " << imm.ubsocket.opcode);
            break;
    }
}

void UrmaSocket::HandlePreWrite(const WriteImmData &imm)
{
    PROF_START(_URMA_IMM_REACH_PROC);
    auto rdma_rx_ops = reinterpret_cast<UrmaRxOps *>(rx_.GetRxOps());
    auto recv_ctl_off = static_cast<uint32_t>(imm.ubsocket.buffer_offset * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    if (UNLIKELY(recv_ctl_off >= recv_buf_size_)) {
        UBS_VLOG_ERR("socket fd(%d) receive invalid imm(opcode: %u, off:%u) off_by_bytes: %u", raw_socket_,
                     static_cast<unsigned>(imm.ubsocket.opcode), static_cast<unsigned>(imm.ubsocket.buffer_offset),
                     recv_ctl_off);
        return;
    }
    auto req = reinterpret_cast<UrmaCtrlMessage *>(recv_buf_addr_ + recv_ctl_off);
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) recv req write_imm(%u:%u) req_id(%lu) seq(%lu)", raw_socket_,
                   static_cast<unsigned>(imm.ubsocket.opcode), static_cast<unsigned>(imm.ubsocket.buffer_offset),
                   req->head.request_id, req->head.sequence_no);
    auto res = rdma_rx_ops->DataReached(this, req->head.sequence_no, imm.data);
    /*
     * Only genuine failures are logged. UBS_LATER_SEQ (stored out of order) and UBS_DEFERRED
     * (enqueued, handled by the ReadV drain in Dispatcher mode) are non-fatal although their
     * codes are negative.
     */
    if (UNLIKELY(res != UBS_OK && res != UBS_LATER_SEQ && res != UBS_DEFERRED)) {
        UBS_VLOG_ERR("socket fd(%d) process large io ctrl message failed: %d", raw_socket_, res);
    }
    PROF_END(_URMA_IMM_REACH_PROC, true);
}

/* ========= Table-free ack dedup: slot in-flight flag + seq comparison ========= */

void UrmaSocket::ReleasePendingTxMsgs() noexcept
{
    /* Disconnect fallback: acks never arrive on an abnormal disconnect, leaving the
     * block_refs of in-flight data messages unclaimed. Take the ring's in-flight
     * accounting window [reclaim, alloc), walk the slots inside it chained by
     * head.message_size, and DecRef+delete the block_refs of data messages holding
     * real pointers; sentinel and cleared slots are skipped. Destruction is
     * single-threaded and lock-free; must run before send_buf is handed to the reaper. */
    if (send_buf_ == nullptr || send_buf_addr_ == 0) {
        return;
    }
    const uint64_t chunk = UrmaSockBuf::kChunkSize;
    const uint64_t cap_mask = send_buf_->Capacity() - 1;
    uint64_t pos = 0;
    uint64_t alloc_tail = 0;
    if (!send_buf_->PendingWindow(pos, alloc_tail)) {
        return;
    }
    while (pos < alloc_tail) {
        auto *head = reinterpret_cast<UrmaMessageHead *>(send_buf_addr_ + (pos & cap_mask));
        /* relaxed load: teardown runs after the poller has quiesced this socket
         * (fd retired before UnInitialize), no concurrent reader/writer to pair with */
        const auto user_ctx = __atomic_load_n(&head->user_ctx, __ATOMIC_RELAXED);
        if (user_ctx != 0 && user_ctx != URMA_INLINE_USER_CTX_SENTINEL) {
            auto *block_refs_ptr = reinterpret_cast<std::vector<BlockRef> *>(user_ctx);
            for (auto &block_ref : *block_refs_ptr) {
                block_ref.block->DecRef();
            }
            delete block_refs_ptr;
            /* idempotency: clear the flag so a repeated walk of the same window (the
             * fallback already ran once, or the destructor runs it again) cannot
             * double-free the same block_refs */
            __atomic_store_n(&head->user_ctx, 0, __ATOMIC_RELAXED);
        }
        const auto msg_size = head->message_size;
        if (msg_size == 0) {
            /* Since ctrl-only notifications moved to zero-payload SEND_WITH_IMM (no
             * send_buf slot), every pending slot carries a valid message_size. A zero
             * here means accounting/content mismatch (e.g. a reserved-never-written
             * region); stepping by a guessed size would misalign the walk and read
             * payload bytes as head fields, dereferencing garbage pointers. Stop. */
            UBS_VLOG_ERR("socket(%d) pending tx walk hit size-0 slot at offset %llu, stop reclaim", raw_socket_,
                         static_cast<unsigned long long>(pos & cap_mask));
            break;
        }
        pos += (msg_size + chunk - 1) / chunk * chunk;
    }
}

/* Table-free ack dedup validation: the slot head is written exclusively by the CPU
 * (acks never write the slot), so identity is validated by comparing slot content
 * directly: (1) null/sentinel direction check (released -> duplicate/late ack; wrong
 * direction -> misrouted-ack defense), (2) seq comparison (blocks late acks that hit
 * a reused slot). The write thread writes sequence_no first and then release-writes
 * user_ctx, so once the poller acquire-reads a non-empty value it must see the
 * matching seq. On failure, log, drop, and return nullptr. */
UrmaMessageHead *UrmaSocket::ValidateAckSlot(const WriteImmData &imm, bool expect_refs, uintptr_t &user_ctx_out) noexcept
{
    const uint64_t send_offset =
        static_cast<uint64_t>(imm.ubsocket.buffer_offset) * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    /* Out-of-range slot: reachable only when the two ends' imm layout/version mismatch
     * (mixed-version deployment) or the peer data is corrupted */
    if (UNLIKELY(send_offset + sizeof(UrmaCtrlMessage) > send_buf_size_)) {
        UBS_VLOG_ERR("socket(%d) drop ack: offset(%llu) outside send buffer", raw_socket_,
                     static_cast<unsigned long long>(send_offset));
        return nullptr;
    }
    auto *head = reinterpret_cast<UrmaMessageHead *>(send_buf_addr_ + send_offset);
    user_ctx_out = __atomic_load_n(&head->user_ctx, __ATOMIC_ACQUIRE);
    /* Slot not in flight: this message's ack was already processed and the slot
     * released, i.e. a duplicate/late ack; dropping it is correct */
    if (user_ctx_out == 0) {
        UBS_VLOG_ERR("socket(%d) drop ack: seq(%lu) offset(%llu) slot idle", raw_socket_,
                     static_cast<unsigned long>(imm.ubsocket.seq), static_cast<unsigned long long>(send_offset));
        return nullptr;
    }
    /* Misrouted ack: opcode routing is one-to-one, so an in-flight flag type that does
     * not match this path means the peer stamped the wrong opcode */
    if (UNLIKELY((user_ctx_out == URMA_INLINE_USER_CTX_SENTINEL) == expect_refs)) {
        UBS_VLOG_ERR("socket(%d) drop ack: seq(%lu) offset(%llu) misplaced user_ctx", raw_socket_,
                     static_cast<unsigned long>(imm.ubsocket.seq), static_cast<unsigned long long>(send_offset));
        return nullptr;
    }
    /* seq is plain-read: the user_ctx acquire above pairs with its release write,
     * so the matching sequence_no is already visible here */
    const auto slot_seq = head->sequence_no;
    /* Identity mismatch: a late ack hitting a reused slot; bursts of these usually
     * indicate a seq width/version mismatch between the two ends (mixed-version
     * deployment) */
    if (UNLIKELY((slot_seq & URMA_IMM_ACK_SEQ_MASK) != imm.ubsocket.seq)) {
        UBS_VLOG_ERR("socket(%d) drop ack: seq(%lu) offset(%llu) slot seq(%lu)", raw_socket_,
                     static_cast<unsigned long>(imm.ubsocket.seq), static_cast<unsigned long long>(send_offset),
                     static_cast<unsigned long>(slot_seq));
        return nullptr;
    }
    return head;
}

void UrmaSocket::HandlePostWrite(const WriteImmData &imm)
{
    uintptr_t user_ctx = 0;
    auto *head = ValidateAckSlot(imm, true, user_ctx);
    if (head == nullptr) {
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
    auto *block_refs_ptr = reinterpret_cast<std::vector<BlockRef> *>(user_ctx);
    /* Relaxed is enough: this poller thread is the only reader of the in-flight flag;
     * cross-thread ordering with slot reuse is enforced by the ring accounting Release.
     * After Release the slot may be reused by the write thread, so head must not be
     * accessed past this point (block_refs_ptr is a local copy of the pointer value) */
    __atomic_store_n(&head->user_ctx, 0, __ATOMIC_RELAXED);
    const uint64_t send_offset = reinterpret_cast<uintptr_t>(head) - send_buf_addr_;
    if (send_buf_ != nullptr && head->message_size > 0) {
        send_buf_->Release(send_offset, head->message_size);
        NotifyWritable(); /* wake blocking writev waiters */
    }
    for (auto &block_ref : *block_refs_ptr) {
        block_ref.block->DecRef();
    }
    delete block_refs_ptr;
}

void UrmaSocket::HandleWriteInBand(const WriteImmData &imm)
{
    PROF_START(_URMA_IMM_REACH_PROC);
    auto urma_rx_ops = reinterpret_cast<UrmaRxOps *>(rx_.GetRxOps());
    const auto recv_offset = static_cast<uint64_t>(imm.ubsocket.buffer_offset) * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    if (UNLIKELY(recv_offset + sizeof(UrmaCtrlMessage) > recv_buf_size_)) {
        UBS_VLOG_ERR("socket fd(%d) receive invalid imm(opcode: %u, off:%u) off_by_bytes: %llu", raw_socket_,
                     static_cast<unsigned>(imm.ubsocket.opcode), static_cast<unsigned>(imm.ubsocket.buffer_offset),
                     static_cast<unsigned long long>(recv_offset));
        PROF_END(_URMA_IMM_REACH_PROC, false);
        return;
    }
    auto req = reinterpret_cast<UrmaCtrlMessage *>(recv_buf_addr_ + recv_offset);
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) recv req write_imm(%u:%u) req_id(%lu) seq(%lu)", raw_socket_,
                   static_cast<unsigned>(imm.ubsocket.opcode), static_cast<unsigned>(imm.ubsocket.buffer_offset),
                   req->head.request_id, req->head.sequence_no);
    auto res = urma_rx_ops->DataReached(this, req->head.sequence_no, imm.data);
    if (LIKELY(res == UBS_OK)) {
        NotifySocketReadable();
    } else if (UNLIKELY(res != UBS_LATER_SEQ && res != UBS_DEFERRED)) {
        UBS_VLOG_ERR("socket fd(%d) process inline io ctrl message failed: %d", raw_socket_, res);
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
        UBS_VLOG_ERR("socket fd(%d) process data read finished failed: %d", raw_socket_, res);
    }
    PROF_END(_URMA_PULL_FINISH_PROC, true);
}

void UrmaSocket::HandleWriteInBandAck(const WriteImmData &imm)
{
    /* inline/ctrl messages carry no block_refs and their in-flight flag is the sentinel
     * value; once validation passes, only the slot is released */
    uintptr_t user_ctx = 0;
    auto *head = ValidateAckSlot(imm, false, user_ctx);
    if (head == nullptr) {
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
    __atomic_store_n(&head->user_ctx, 0, __ATOMIC_RELAXED);
    const uint64_t send_offset = reinterpret_cast<uintptr_t>(head) - send_buf_addr_;
    if (send_buf_ != nullptr && head->message_size > 0) {
        send_buf_->Release(send_offset, head->message_size);
        NotifyWritable(); /* wake blocking writev waiters */
    }
}

Result UrmaSocket::ExchangeSocketResources(bool send_first)
{
    Result ret = DoExchangeSocketResources(send_first);
    if (ret == UBS_OK) {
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
    urma_target_seg_t *local_seg;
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
    local.ex.my_send_buf.size = send_buf_size_;
    local.ex.my_recv_buf.buf = recv_buf_addr_;
    local.ex.my_recv_buf.size = recv_buf_size_;
    local.ex.raw_jetty_id = jetty_->RawJettyId();
    // token交换需要安全通道，当前需约束在安全网络下
    local.ex.jetty_token = jetty_->Token();
    /* will be used to stamp into WRITE_IMM.ubsocket.fd for routing */
    local.ex.local_fd = static_cast<uint32_t>(raw_socket_);
    /* will be used to stamp into WRITE_IMM.ubsocket.gen for routing */
    local.ex.local_gen = SockGeneration();
    local.node = context_->GetLocalIdentifyNode();
    local.uasid = context_->Handle()->uasid;
    local.pool_start_addr = allocator->get_local_start_addr();
    local_seg = allocator->get_local_target_seg(context_, recv_buf_addr_);
    if (local.pool_start_addr == 0 || local_seg == nullptr) {
        UBS_SLOG_ERR("UrmaSocket: Failed local pool address: "
                     << std::hex << local.pool_start_addr << " get local target_seg @0x" << std::hex << recv_buf_addr_);
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }
    UBS_VLOG_TRACE(
        "send buf(0x%lx, %u) recv buf(0x%lx, %u) jetty-id(eid=(%lx:%lx), uasid=%u, id=%u) "
        "seg(start_ptr=0x%lx, seg(va=0x%lx, len=%lu, attr=%x, token_id=%u), user_ctx=0x%lx, mva=0x%lx, token_id=%p",
        send_buf_addr_, send_buf_size_, recv_buf_addr_, recv_buf_size_, local.ex.raw_jetty_id.eid.in6.subnet_prefix,
        local.ex.raw_jetty_id.eid.in6.interface_id, local.ex.raw_jetty_id.uasid, local.ex.raw_jetty_id.id,
        local.pool_start_addr, local_seg->seg.ubva.va, local_seg->seg.len, local_seg->seg.attr, local_seg->seg.token_id,
        local_seg->user_ctx, local_seg->mva, local_seg->token_id);
    local.seg = local_seg->seg;
    local.ex.seg_token = local_seg->seg.token_id;

    /* jetty 建好即预挂空 recv WR：对端 import 本端 jetty 后随时可能发首包。
     * 原先在 exchange 收尾（收到对端 ack）才挂，高并发建链风暴下本端收尾被拖慢超过 RNR 重试窗口时，
     * 对端首包无 recv WR 可用 → status=10(RNR耗尽) → context 熔断 300s → 全量降级 TCP */
    if (jetty_->IsDedicated()) {
        empty_recv_sge_.tseg = local_seg;
        PostEmptyRecvWorkerRecords(CalcJfrDepth());
    } else {
        /* Recv WRs are prefilled in shared jetty pool's initialization
         * Here just setup empty_recv_seg_ and empty_recv_wr_ */
        empty_recv_sge_.tseg = local_seg;
        empty_recv_wr_.user_ctx = 0;
    }

    if (send_first) {
        if (SocketConnHelper::SendSocketData(raw_socket_, &local, sizeof(local), CONTROL_PLANE_TIMEOUT_MS) !=
            sizeof(local)) {
            UBS_VLOG_ERR("UrmaSocket send socket(%d) data size(%zu) failed.", raw_socket_, sizeof(local));
            ack_ret = UBS_TCP_EXCHANGE;
            goto CLEAN_URMA_RESOURCE;
        }
    }

    if (SocketConnHelper::RecvSocketData(raw_socket_, &peer, sizeof(peer), CONTROL_PLANE_TIMEOUT_MS) != sizeof(peer)) {
        UBS_VLOG_ERR("UrmaSocket recv socket(%d) data size(%zu) failed.", raw_socket_, sizeof(peer));
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }

    if (UNLIKELY(jetty_->ImportRemoteJetty(context_, peer.ex.raw_jetty_id, peer.ex.jetty_token) != UBS_OK)) {
        UBS_VLOG_ERR("UrmaSocket import remote jetty failed.", raw_socket_, sizeof(peer));
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }

    local_ctrl_target_seg_ = local_seg;

    if (!send_first) {
        if (SocketConnHelper::SendSocketData(raw_socket_, &local, sizeof(local), CONTROL_PLANE_TIMEOUT_MS) !=
            sizeof(local)) {
            UBS_VLOG_ERR("UrmaSocket send socket(%d) data size(%zu) failed.", raw_socket_, sizeof(local));
            ack_ret = UBS_TCP_EXCHANGE;
            goto CLEAN_URMA_RESOURCE;
        }
    }

    if (SocketConnHelper::SendSocketData(raw_socket_, &ack_ret, sizeof(ack_ret), CONTROL_PLANE_TIMEOUT_MS) !=
        sizeof(ack_ret)) {
        UBS_VLOG_ERR("UrmaSocket send socket(%d) data size(%zu) failed.", raw_socket_, sizeof(ack_ret));
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }
    if (SocketConnHelper::RecvSocketData(raw_socket_, &peer_ret, sizeof(peer_ret), CONTROL_PLANE_TIMEOUT_MS) !=
        sizeof(peer_ret)) {
        UBS_VLOG_ERR("UrmaSocket recv socket(%d) data size(%zu) failed.", raw_socket_, sizeof(ack_ret));
        ack_ret = UBS_TCP_EXCHANGE;
        goto CLEAN_URMA_RESOURCE;
    }

    {
        std::lock_guard<std::mutex> guard(ctrl_mutex_);
        rmt_send_buf_addr_ = peer.ex.my_send_buf.buf;
        rmt_recv_buf_addr_ = peer.ex.my_recv_buf.buf;
        remote_uasid_ = peer.uasid;
        remote_user_tseg.token_id = peer.ex.seg_token;
        remote_user_tseg.token_value.token = peer.ex.seg_token;
        peer_node_ = peer.node;
        auto shared = SharedJetty();
        if (shared != nullptr) {
            shared->SetPeerFd(peer.ex.local_fd);
            shared->SetPeerGen(peer.ex.local_gen);
        }
        SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    }
    UBS_VLOG_TRACE("urma socket exchange socket result success, peer buf=(0x%lx:0x%lx), local buf=(0x%lx:0x%lx)",
                   peer.ex.my_send_buf.buf, peer.ex.my_recv_buf.buf, local.ex.my_send_buf.buf,
                   local.ex.my_recv_buf.buf);
    return UBS_OK;

CLEAN_URMA_RESOURCE:
    DestroyUrmaResources();

    return ack_ret;
}

void UrmaSocket::PostEmptyRecvWorkerRecords(uint32_t count)
{
    urma_jfr_wr_t *bad_wr = nullptr;
    for (auto i = 0U; i < count; i++) {
        if (jetty_->PostRecvWr(&empty_recv_wr_, &bad_wr) != URMA_SUCCESS) {
            UBS_SLOG_ERR("[URMA_API] Failed to post recv wr for WRITE_IMM failed with index: " << i);
        }
    }
}

/* ==================== 全异步 server 建链专用注入方法（无 friend 通道） ==================== */

Result UrmaSocket::BuildLocalSegExInfo(UrmaSockSegExInfo &local) noexcept
{
    if (UNLIKELY(context_ == nullptr || jetty_ == nullptr || send_buf_ == nullptr)) {
        UBS_SLOG_ERR("UrmaSocket: BuildLocalSegExInfo resource not created, fd=" << raw_socket_);
        return UBS_ERROR;
    }

    auto allocator = UrmaBackend::Instance().GetAllocator();
    local.ex.my_send_buf.buf = send_buf_addr_;
    local.ex.my_send_buf.size = send_buf_size_;
    local.ex.my_recv_buf.buf = recv_buf_addr_;
    local.ex.my_recv_buf.size = recv_buf_size_;
    local.ex.raw_jetty_id = jetty_->RawJettyId();
    /* token 交换需要安全通道，当前需约束在安全网络下 */
    local.ex.jetty_token = jetty_->Token();
    local.ex.local_fd = static_cast<uint32_t>(raw_socket_);
    /* fd 世代全量值通告对端: 对端盖进 WRITE_IMM.ubsocket.gen 供池化接收 CQE 世代校验 */
    local.ex.local_gen = SockGeneration();
    local.node = context_->GetLocalIdentifyNode();
    local.uasid = context_->Handle()->uasid;
    local.pool_start_addr = allocator->get_local_start_addr();
    urma_target_seg_t *local_seg = allocator->get_local_target_seg(context_, recv_buf_addr_);
    if (UNLIKELY(local.pool_start_addr == 0 || local_seg == nullptr)) {
        UBS_SLOG_ERR("UrmaSocket: BuildLocalSegExInfo failed, pool_start=0x" << std::hex << local.pool_start_addr
                                                                             << " fd=" << raw_socket_);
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
        UBS_SLOG_ERR("UrmaSocket: ImportPeerSegments jetty not created, fd=" << raw_socket_);
        return UBS_ERROR;
    }

    auto allocator = UrmaBackend::Instance().GetAllocator();
    if (UNLIKELY(jetty_->ImportRemoteJetty(context_, peer.ex.raw_jetty_id, peer.ex.jetty_token) != UBS_OK)) {
        UBS_SLOG_ERR("UrmaSocket: import remote jetty failed, fd=" << raw_socket_);
        return UBS_TCP_EXCHANGE;
    }

    local_ctrl_target_seg_ = (local_ctrl_target_seg_ != nullptr) ?
                                 local_ctrl_target_seg_ :
                                 allocator->get_local_target_seg(context_, recv_buf_addr_);
    auto shared = SharedJetty();
    if (shared != nullptr) {
        shared->SetPeerFd(peer.ex.local_fd);
        shared->SetPeerGen(peer.ex.local_gen);
    }
    if (jetty_->IsDedicated() && local_ctrl_target_seg_ != nullptr) {
        empty_recv_sge_.tseg = local_ctrl_target_seg_;
        /* 异步路径: 预投深度见 DoExchangeSocketResources 处注释 */
        PostEmptyRecvWorkerRecords(CalcJfrDepth());
    } else if (!jetty_->IsDedicated() && local_ctrl_target_seg_ != nullptr) {
        /* Recv WRs are prefilled in shared jetty pool's initialization
        * Here just setup empty_recv_seg_ and empty_recv_wr_ */
        empty_recv_sge_.tseg = local_ctrl_target_seg_;
        empty_recv_wr_.user_ctx = 0;
    }
    return UBS_OK;
}

void UrmaSocket::CommitRemotePeer(const UrmaSockSegExInfo &peer) noexcept
{
    std::lock_guard<std::mutex> guard(ctrl_mutex_);
    rmt_send_buf_addr_ = peer.ex.my_send_buf.buf;
    rmt_recv_buf_addr_ = peer.ex.my_recv_buf.buf;
    remote_uasid_ = peer.uasid;
    remote_user_tseg.token_id = peer.ex.seg_token;
    remote_user_tseg.token_value.token = peer.ex.seg_token;
    peer_node_ = peer.node;
    if (jetty_ != nullptr) {
        auto shared = SharedJetty();
        if (shared != nullptr) {
            shared->SetPeerFd(peer.ex.local_fd);
            shared->SetPeerGen(peer.ex.local_gen);
        }
    }
    SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
}

} // namespace urma
} // namespace ubs
} // namespace ock