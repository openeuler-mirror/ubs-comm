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
#include <cerrno>
#include <cstdlib>

#include "tx_rx/urma_data_rx_inflight.h"
#include "urma_poller_agg.h"
#include "urma_setting.h"

namespace ock {
namespace ubs {
namespace urma {
namespace {
/* the wakeup message carries no payload; a 1-byte sge is enough to satisfy the verbs */
constexpr uint32_t WAKEUP_MSG_LEN = 1;
constexpr uint32_t WAKEUP_BUF_SIZE = 64;
constexpr uint32_t WAKEUP_BUF_ALIGN = 4096;
constexpr uint32_t WAKEUP_QUEUE_DEPTH = 16;

/* Hint the CPU during idle spin (pause/yield). Kept for heavy-load / SMT-friendly
 * busy-poll; the DrainCqes call site is commented out for now to keep poll density. */
ALWAYS_INLINE void PollerCpuYield() noexcept
{
#if defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    asm volatile("pause" ::: "memory");
#else
    std::this_thread::yield();
#endif
}
} // namespace

Result UrmaDedicatedJfcAggPoller::Start(const UrmaAppPollerStartOptions &options) noexcept
{
    if (jfce_ != nullptr) {
        UBS_VLOG_INFO("Already started");
        return UBS_OK;
    }
    jfce_ = options.jfce;
    handler_ = options.handler;
    index_ = options.index;
    tick_hooks_ = options.tick_hooks;
    jfc_vector_.assign(options.jfcVector.begin(), options.jfcVector.end());
    UBS_VLOG_TRACE("agg poller %d started", index_);
    return UBS_OK;
}

void UrmaDedicatedJfcAggPoller::Stop() noexcept
{
    if (jfce_ == nullptr) {
        UBS_VLOG_INFO("Not started");
        return;
    }
    stopping_ = true;
    jfc_vector_.clear();
    jfce_ = nullptr;
}

UrmaJfcePtr UrmaDedicatedJfcAggPoller::Jfce() const noexcept
{
    return jfce_;
}

Result UrmaDedicatedJfcAggPoller::SelectJfc(UrmaJfcPtr &jfc) noexcept
{
    if (UNLIKELY(jfce_ == nullptr) || UNLIKELY(jfc_vector_.empty())) {
        UBS_VLOG_INFO("Not started");
        return UBS_ERROR;
    }
    if (jfc_vector_.size() == 1) {
        jfc = jfc_vector_[0];
        return UBS_OK;
    }

    uint32_t seq = seq_.fetch_add(1);
    jfc = jfc_vector_[seq % jfc_vector_.size()];
    return UBS_OK;
}

Result UrmaDedicatedJfcAggPoller::poll() noexcept
{
    if (jfc_vector_.empty() || handler_ == nullptr) {
        UBS_VLOG_ERR("poller(%d) invalid to poll and dispatch.", index_);
        return UBS_ERROR;
    }

    constexpr int32_t POLL_BATCH_SIZE = 32;
    urma_cr_t crs[POLL_BATCH_SIZE]{};

    uint32_t jfc_cnt = jfc_vector_.size();
    constexpr uint32_t MAX_JFC_CNT = 16; /* aligned with UrmaAggPollerSet::VerifyOptions limit */
    uint32_t wait_cnt = jfc_cnt < MAX_JFC_CNT ? jfc_cnt : MAX_JFC_CNT;
    urma_jfc_t *ev_jfc[MAX_JFC_CNT]{};
    uint32_t ack[MAX_JFC_CNT];
    for (auto &ackCnt : ack) {
        ackCnt = 1;
    }

    auto jfce_cnt = UrmaApi::urma_wait_jfc(jfce_->GetRawJfce(), wait_cnt, 0, ev_jfc);
    if (UNLIKELY(jfce_cnt < 0)) {
        UBS_VLOG_ERR("[URMA_API] wait jfc failed return: %d, errno: %d", jfce_cnt, errno);
        return UBS_ERROR;
    }
    if (tick_hooks_.on_poll_cycle != nullptr) {
        tick_hooks_.on_poll_cycle();
    }
    if (jfce_cnt == 0) {
        return UBS_OK; /* nothing pending: fd is clear until the next completion re-fires it */
    }
    UrmaApi::urma_ack_jfc(ev_jfc, ack, static_cast<uint32_t>(jfce_cnt));

    for (uint32_t i = 0; i < jfc_cnt; ++i) {
        jfc_vector_[i]->Rearm(false);
    }
    while (!stopping_) {
        bool finish = true;
        for (uint32_t i = 0; i < jfc_cnt; ++i) {
            auto cnt = jfc_vector_[i]->Poll(POLL_BATCH_SIZE, crs);
            if (UNLIKELY(cnt == 0)) {
                continue;
            }
            if (UNLIKELY(cnt < 0)) {
                UBS_VLOG_ERR("[URMA_API] poll jfc failed return: %d", cnt);
                return UBS_ERROR;
            }
            finish = false;

            auto result = handler_(0, cnt, crs, jfc_vector_[i]->Context());
#ifdef UBS_LOG_TRACE_ENABLED
            UBS_VLOG_TRACE("cqe handler processed (%d) and return %d, continue polling", cnt, result);
#else
            (void)result;
#endif
        }
        if (finish) {
            break;
        }
    }
    return UBS_OK;
}

/****************************************************************/
UrmaJfcePtr UrmaSharedJfcAggPollerWithThread::Jfce() const noexcept
{
    return jfce_;
}

Result UrmaSharedJfcAggPollerWithThread::SelectJfc(UrmaJfcPtr &jfc) noexcept
{
    if (UNLIKELY(jfce_ == nullptr) || UNLIKELY(jfc_vector_.empty())) {
        UBS_VLOG_INFO("Not started");
        return UBS_ERROR;
    }
    if (jfc_vector_.size() == 1) {
        jfc = jfc_vector_[0];
        return UBS_OK;
    }

    uint32_t seq = seq_.fetch_add(1);
    jfc = jfc_vector_[seq % jfc_vector_.size()];
    return UBS_OK;
}

Result UrmaSharedJfcAggPollerWithThread::Start(const UrmaAppPollerStartOptions &options) noexcept
{
    if (started_.load()) {
        UBS_VLOG_DEBUG("Already started");
        return UBS_OK;
    }

    jfce_ = options.jfce;
    cqe_handler_ = options.handler;
    index_ = options.index;
    busy_poll_ = options.busyPoll;
    tick_hooks_ = options.tick_hooks;
    jfc_vector_.assign(options.jfcVector.begin(), options.jfcVector.end());
    /* a poller serves exactly one ctx: all its jfcs were selected for the same ctx, so the
     * first one's ctx is the poller's */
    urma_ctx_ = jfc_vector_.empty() ? UrmaContextPtr() : jfc_vector_.front()->Context();

    if (cqe_handler_ == nullptr) {
        UBS_VLOG_ERR("Failed to start urma agg poller %d as cqe_handler is nullptr", index_);
        return UBS_ERROR;
    }

    /* busy poll exits on its own by re-checking stopping_, so the loopback wakeup jetty is
     * only needed for the blocking event-poll path. */
    if (!busy_poll_) {
        auto wakeup_result = SetupWakeupJetty();
        if (UNLIKELY(wakeup_result != UBS_OK)) {
            UBS_VLOG_ERR("Failed to start urma agg poller %d as wakeup jetty setup failed", index_);
            return wakeup_result;
        }
    }

    thread_ = std::thread(&UrmaSharedJfcAggPollerWithThread::RunInThread, this);

    /* wait for 5 seconds to ensure the thread is started */
    for (uint16_t i = 0; i < 5000L; i++) {
        if (started_.load()) {
            break;
        } else {
            usleep(1000L);
        }
    }

    UBS_VLOG_TRACE("agg poller %d started", index_);
    return UBS_OK;
}

void UrmaSharedJfcAggPollerWithThread::Stop() noexcept
{
    if (!started_.load() && !thread_.joinable()) {
        UBS_VLOG_DEBUG("Not started");
        return;
    }

    StopInner();
    started_.store(false);
}

void UrmaSharedJfcAggPollerWithThread::StopInner() noexcept
{
    /*
     * Message-triggered wakeup. Setting stopping_ alone cannot release the indefinitely blocking
     * urma_wait_jfc(-1); posting a loopback message generates a completion on the poller jfc so
     * the thread wakes up, observes stopping_ and exits. No signal is sent, which avoids the
     * harmless-but-noisy "wait jfc ioctl failed, errno=EINTR" logs from liburma.
     */
    stopping_.store(true);
    /* Bypass the in-flight gate for the stop knock: teardown must always post for real (a
     * pending unreaped wake rouses the thread too, but the join below blocks on it, so do
     * not rely on that). The FC deactivate gate is already closed at this point, so no
     * releaser wakes race this store. */
    wake_in_flight_.store(false, std::memory_order_release);
    if (UNLIKELY(!Wakeup() && started_.load(std::memory_order_acquire) && !busy_poll_)) {
        UBS_VLOG_ERR("Wakeup poller(%d) failed on stop, join may block", index_);
    }

    if (thread_.joinable()) {
        thread_.join();
    }

    DestroyWakeupJetty();
}

Result UrmaSharedJfcAggPollerWithThread::SetupWakeupJetty() noexcept
{
    if (UNLIKELY(jfc_vector_.empty())) {
        UBS_VLOG_ERR("Failed to setup wakeup jetty for poller(%d) as there is no jfc", index_);
        return UBS_ERROR;
    }

    auto ctx = jfc_vector_[0]->Context();
    if (UNLIKELY(ctx == nullptr)) {
        UBS_VLOG_ERR("Failed to setup wakeup jetty for poller(%d) as context is null", index_);
        return UBS_ERROR;
    }

    /* step1: allocate and register a small local buffer as the loopback message payload */
    if (UNLIKELY(posix_memalign(&wakeup_buf_, WAKEUP_BUF_ALIGN, WAKEUP_BUF_SIZE) != 0 || wakeup_buf_ == nullptr)) {
        UBS_VLOG_ERR("Failed to allocate wakeup buffer for poller(%d)", index_);
        wakeup_buf_ = nullptr;
        return UBS_ERROR;
    }
    memset(wakeup_buf_, 0, WAKEUP_BUF_SIZE);

    urma_reg_seg_flag_t seg_flag{};
    seg_flag.value = 0;
    seg_flag.bs.token_policy = URMA_TOKEN_NONE;
    seg_flag.bs.cacheable = URMA_NON_CACHEABLE;
    seg_flag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;

    urma_seg_cfg_t seg_cfg{};
    seg_cfg.va = reinterpret_cast<uint64_t>(wakeup_buf_);
    seg_cfg.len = WAKEUP_BUF_SIZE;
    seg_cfg.token_id = ctx->TokenId();
    seg_cfg.flag = seg_flag;
    seg_cfg.flag.bs.token_id_valid = (seg_cfg.token_id != nullptr) ? URMA_TOKEN_ID_VALID : URMA_TOKEN_ID_INVALID;
    seg_cfg.user_ctx = 0;
    seg_cfg.iova = 0;

    errno = 0;
    wakeup_seg_ = UrmaApi::urma_register_seg(ctx->Handle(), &seg_cfg);
    if (UNLIKELY(wakeup_seg_ == nullptr)) {
        errno = UrmaErrnoConverter::ConvertErrno(errno, UrmaApiGroup::UAG_RESOURCE);
        UBS_VLOG_ERR("[URMA_API] Failed to register wakeup segment for poller(%d), errno: %d", index_, errno);
        DestroyWakeupJetty();
        return UBS_ERROR;
    }

    /* step2: create a jfs/jfr bound to the poller jfc and the loopback jetty, reusing the same
     * sequence as the data path (UrmaSocket::CreateUrmaResources) through the shared helper. */
    UrmaJfrPtr wakeup_jfr;
    auto trans_mode = UrmaTransModeOf(UrmaSetting::UBS_TRANS_MODE);
    auto tp_type = UrmaTpTypeOf(UrmaSetting::UBS_TRANS_MODE);
    if (UNLIKELY(ctx->CreateJfrJetty(jfc_vector_[0], WAKEUP_QUEUE_DEPTH, WAKEUP_QUEUE_DEPTH, trans_mode, tp_type,
                                     wakeup_jfr, wakeup_jetty_) != UBS_OK)) {
        UBS_VLOG_ERR("Failed to create wakeup jetty for poller(%d)", index_);
        DestroyWakeupJetty();
        return UBS_ERROR;
    }

    /* step3: import the local jetty as the loopback target used by the send WR */
    auto jetty_id = wakeup_jetty_->RawJettyId();
    uint32_t token = wakeup_jetty_->Token();
    if (UNLIKELY(wakeup_jetty_->ImportRemoteJetty(jetty_id, token) != UBS_OK)) {
        UBS_VLOG_ERR("Failed to import loopback wakeup jetty for poller(%d)", index_);
        DestroyWakeupJetty();
        return UBS_ERROR;
    }

    /* step4: pre-post a recv WR so the loopback send always finds a buffer (no RNR retry) */
    wakeup_recv_sge_.addr = reinterpret_cast<uint64_t>(wakeup_buf_);
    wakeup_recv_sge_.len = WAKEUP_MSG_LEN;
    wakeup_recv_sge_.tseg = wakeup_seg_;
    wakeup_recv_sge_.user_tseg = nullptr;
    wakeup_recv_wr_.src.sge = &wakeup_recv_sge_;
    wakeup_recv_wr_.src.num_sge = 1;
    wakeup_recv_wr_.user_ctx = 0;
    wakeup_recv_wr_.next = nullptr;

    urma_jfr_wr_t *bad_recv_wr = nullptr;
    if (UNLIKELY(wakeup_jetty_->PostRecvWr(&wakeup_recv_wr_, &bad_recv_wr) != URMA_SUCCESS)) {
        UBS_VLOG_ERR("[URMA_API] Failed to pre-post wakeup recv WR for poller(%d), errno: %d", index_, errno);
        DestroyWakeupJetty();
        return UBS_ERROR;
    }

    UBS_VLOG_TRACE("wakeup jetty for poller(%d) is ready", index_);
    return UBS_OK;
}

bool UrmaSharedJfcAggPollerWithThread::Wakeup() noexcept
{
    if (UNLIKELY(wakeup_jetty_ == nullptr || wakeup_seg_ == nullptr)) {
        if (busy_poll_ || !started_.load(std::memory_order_acquire)) {
            /* A busy-poll spin thread exits on its own via stopping_; no wake is needed
             * (or possible). A poller that has not started yet is the same. */
            return true;
        }
        /* The jetty is already torn down (after Stop): the wake cannot land, the caller rolls back and retries. */
        UBS_VLOG_ERR("Wakeup poller(%d) failed as wakeup jetty is not ready", index_);
        return false;
    }

    /* Door-knock coalescing: at most one unreaped wakeup send per poller. A wake carries no
     * payload, so while one is still pending further posts add no information - they only
     * pile onto the 16-slot wakeup JFS and, when this thread's reap cadence stretches
     * (multi-poller fan-in under load), overflow with ENOMEM. Skipping is safe: the pending
     * send's CQE rouses this thread, whose reap round ends in the batch-tail DrainOwnThread
     * settling all waiters it owns. The plain load keeps the coalesced path a read: only the
     * first caller pays the arming exchange. */
    if (wake_in_flight_.load(std::memory_order_relaxed) ||
        wake_in_flight_.exchange(true, std::memory_order_acq_rel)) {
        return true;
    }

    urma_sge_t src_sge{};
    src_sge.addr = reinterpret_cast<uint64_t>(wakeup_buf_);
    src_sge.len = WAKEUP_MSG_LEN;
    src_sge.tseg = wakeup_seg_;
    src_sge.user_tseg = nullptr;

    /* user_ctx = 0 so the sender completion is ignored by HandleCqe; the recv completion uses
     * URMA_CR_OPC_SEND which HandleCqe does not act on. */
    urma_jfs_wr_t wr{};
    wr.opcode = URMA_OPC_SEND;
    wr.user_ctx = 0;
    wr.send.src.sge = &src_sge;
    wr.send.src.num_sge = 1;
    wr.send.imm_data = 0;
    wr.next = nullptr;
    wr.flag.bs.complete_enable = 1;
    wr.flag.bs.inline_flag = 0;

    urma_jfs_wr_t *bad_wr = nullptr;
    auto ret = wakeup_jetty_->PostSendWr(&wr, &bad_wr);
    if (UNLIKELY(ret != URMA_SUCCESS)) {
        /* Not delivered: roll the in-flight mark back so the next attempt posts for real, and
         * return false so the caller rolls the wake marks back and retries on the next
         * release (the idle tick is the further fallback). */
        wake_in_flight_.store(false, std::memory_order_release);
        UBS_VLOG_ERR("[URMA_API] Failed to post wakeup message for poller(%d), ret: %d, errno: %d", index_, ret, errno);
        return false;
    }
    /* Delivered. The loopback send consumed one pre-posted recv WR, so re-post one
     * immediately (steady-state depth 1); otherwise the next wake would fail for lack of a
     * receive buffer. The stop path skips the re-post, keeping the baseline "destroy the
     * jetty with an empty receive queue" semantics. A failed re-post is logged only - the
     * wake itself landed (its send CQE rouses this thread), and the next wake cycle's
     * re-post restores the depth; the caller's retry path plus the idle tick are the
     * further fallback. */
    if (!stopping_.load(std::memory_order_acquire)) {
        urma_jfr_wr_t *bad_recv_wr = nullptr;
        if (UNLIKELY(wakeup_jetty_->PostRecvWr(&wakeup_recv_wr_, &bad_recv_wr) != URMA_SUCCESS)) {
            UBS_VLOG_ERR("[URMA_API] Failed to re-post wakeup recv WR for poller(%d), errno: %d", index_, errno);
        }
    }
    return true;
}

void UrmaSharedJfcAggPollerWithThread::DestroyWakeupJetty() noexcept
{
    /* release the jetty first: it unimports the loopback target and releases jfs/jfr */
    wakeup_jetty_ = nullptr;

    if (wakeup_seg_ != nullptr) {
        if (LIKELY(UrmaApi::IsLoaded())) {
            auto ret = UrmaApi::urma_unregister_seg(wakeup_seg_);
            if (UNLIKELY(ret != URMA_SUCCESS)) {
                errno = UrmaErrnoConverter::Convert(ret, UrmaApiGroup::UAG_RESOURCE);
                UBS_VLOG_WARN("[URMA_API] Failed to unregister wakeup segment, errno: %d", errno);
            }
        }
        wakeup_seg_ = nullptr;
    }

    if (wakeup_buf_ != nullptr) {
        free(wakeup_buf_);
        wakeup_buf_ = nullptr;
    }

    wakeup_recv_wr_ = {};
    wakeup_recv_sge_ = {};
    wake_in_flight_.store(false, std::memory_order_release);
}

void UrmaSharedJfcAggPollerWithThread::RunInThread() noexcept
{
    started_.store(true);
    UBS_VLOG_DEBUG("thread for urma agg poller(%d) is started", index_);
    std::string thread_name = "ubs_poller_" + std::to_string(index_);
    pthread_setname_np(pthread_self(), thread_name.c_str());

    if (busy_poll_) {
        BusyPoll();
    } else {
        EventPoll();
    }

    UBS_VLOG_DEBUG("thread for urma agg poller(%d) exiting", index_);
}

void UrmaSharedJfcAggPollerWithThread::BusyPoll() noexcept
{
    constexpr int32_t POLL_BATCH_SIZE = 32;
    urma_cr_t crs[POLL_BATCH_SIZE]{};
    uint32_t cycle_div = 0;
    while (!stopping_) {
        for (auto jfc_ : jfc_vector_) {
            try {
                int polled_count = jfc_->Poll(POLL_BATCH_SIZE, crs);
                if (polled_count > 0) { /* if polled */
                    auto result = cqe_handler_(0, polled_count, crs, jfc_->Context());
                    if (UNLIKELY(result != UBS_OK)) {
                        UBS_VLOG_INFO("cqe handler processed and return %d, continue polling", result);
                    }
                } else {
                    // TODO
                }
            } catch (...) {
                UBS_VLOG_ERR("Exception caught in UrmaSharedJfcAggPollerWithThread");
            }
        }
        /* Busy-poll hot loop: probe the cycle hook only every 64 rounds so the clock read +
         * division inside the time page does not dominate each spin iteration. */
        if (tick_hooks_.on_poll_cycle != nullptr && (cycle_div++ & 0x3FU) == 0) {
            tick_hooks_.on_poll_cycle();
        }
    }
}

void UrmaSharedJfcAggPollerWithThread::EventPoll() noexcept
{
    constexpr uint32_t MAX_EV_JFC_CNT = 64;
    uint32_t jfc_cnt = jfc_vector_.size();
    if (UNLIKELY(jfc_cnt == 0 || jfc_cnt > MAX_EV_JFC_CNT)) {
        UBS_VLOG_ERR("Invalid jfc count(%u) for agg poller(%d)", jfc_cnt, index_);
        return;
    }
    urma_jfc_t *ev_jfc[MAX_EV_JFC_CNT] = {nullptr};
    uint32_t ack[MAX_EV_JFC_CNT];
    for (auto &ackCnt : ack) {
        ackCnt = 1;
    }
    /* Idle tick: the wait timeout is decided at startup; the timeout action belongs to the
     * registrant (the poller stays unaware of upper layers). With no action registered, a
     * timeout does nothing. See FcEventPollWaitMs for the fallback semantics. */
    while (!stopping_) {
        try {
            auto cnt = UrmaApi::urma_wait_jfc(jfce_->GetRawJfce(), jfc_cnt, tick_hooks_.wait_timeout_ms, ev_jfc);
            /*
             * Ack the returned jfc events before any early exit. The loopback wakeup message is a
             * real jfc event; if it is left unacked, urma_delete_jfc later fails with
             * "There is jfc event and it must be acked".
             */
            if (cnt > 0) {
                UrmaApi::urma_ack_jfc(ev_jfc, ack, cnt);
            }
            if (stopping_) {
                break;
            }
            if (cnt < 0) {
                if (errno == EINTR || errno == EAGAIN) {
                    continue; /* interrupted by an unrelated signal, re-check stopping_ */
                }
                UBS_VLOG_ERR("[URMA_API] Failed to wait jfc cnt: %d, errno: %d", cnt, errno);
                stopping_ = true;
                break;
            }
            /* Refresh hooks fire on every wait return - both a real event (cnt > 0) and the
             * bounded timeout (cnt == 0). The time page only acts on index 0, throttled. */
            if (tick_hooks_.on_poll_cycle != nullptr) {
                tick_hooks_.on_poll_cycle();
            }
            if (UNLIKELY(cnt == 0)) {
                /* Timed out (or the driver returned spuriously): let the registrant drive this
                 * thread's pending work. */
                if (tick_hooks_.on_wait_timeout != nullptr) {
                    tick_hooks_.on_wait_timeout();
                }
                continue;
            }
            DrainCqes(ev_jfc, static_cast<uint32_t>(cnt));
        } catch (...) {
            UBS_VLOG_ERR("Exception caught in UrmaSharedJfcAggPollerWithThread");
        }
    }
}

void UrmaSharedJfcAggPollerWithThread::RearmJfcs(urma_jfc_t **ev_jfc, uint32_t jfc_cnt) noexcept
{
    for (uint32_t i = 0; i < jfc_cnt; ++i) {
        if (UNLIKELY(ev_jfc[i] == nullptr)) {
            continue;
        }
        auto rearmRet = UrmaApi::urma_rearm_jfc(ev_jfc[i], false);
        if (UNLIKELY(rearmRet != URMA_SUCCESS)) {
            errno = UrmaErrnoConverter::Convert(rearmRet, UrmaApiGroup::UAG_COMPLETION);
            UBS_VLOG_ERR("[URMA_API] rearm jfc(%u) failed return: %d, errno: %d", ev_jfc[i]->jfc_id.id, rearmRet,
                         errno);
        }
    }
}

Result UrmaSharedJfcAggPollerWithThread::DrainCqes(urma_jfc_t **ev_jfc, uint32_t jfc_cnt) noexcept
{
    int32_t POLL_BATCH_SIZE = UrmaSetting::UBS_POLL_BATCH_COUNT;
    constexpr uint64_t MAX_JFC_CONTINUOUS_POLL_NS = 100 * 1000;
    urma_cr_t crs[POLL_BATCH_SIZE]{};

    /* Wake-ring maintenance (owner thread). The drain loop below runs until every JFC
     * reports empty, so any pending wakeup CQEs are reaped within this round and a fresh
     * wake may be armed from this point on. */
    wake_in_flight_.store(false, std::memory_order_release);

    const uint64_t spin_budget_ns = static_cast<uint64_t>(UrmaSetting::UBS_POLLER_SPIN_US) * 1000ULL;
    while (!stopping_) {
        /* Timestamp of the first empty poll in this idle stretch; 0 means still busy / not timing yet. */
        uint64_t idle_start_ns = 0;
        uint32_t idle_rounds = 0;
        while (!stopping_) {
            bool any_progress = false;
            for (uint32_t i = 0; i < jfc_cnt; ++i) {
                if (UNLIKELY(ev_jfc[i] == nullptr)) {
                    continue;
                }
                auto cnt = UrmaApi::urma_poll_jfc(ev_jfc[i], POLL_BATCH_SIZE, crs);
                if (UNLIKELY(cnt < 0)) {
                    UBS_VLOG_ERR("[URMA_API] poll jfc failed return: %d", cnt);
                    RearmJfcs(ev_jfc, jfc_cnt);
                    UrmaRxReadingInflight::Reset();
                    return UBS_ERROR;
                }
                if (cnt == 0) {
                    continue;
                }
                any_progress = true;
                auto result = cqe_handler_(0, cnt, crs, urma_ctx_);
#ifdef UBS_LOG_TRACE_ENABLED
                UBS_VLOG_TRACE("cqe handler processed (%d) and return %d, continue polling", cnt, result);
#else
                (void)result;
#endif
            }
            if (any_progress) {
                idle_start_ns = 0;
                idle_rounds = 0;
                continue;
            }

            const bool has_read_inflight = (UrmaRxReadingInflight::Counter() > 0);
            /* UBS_POLLER_SPIN_US=0 only zeros the no-inflight path; READ inflight keeps >=100us. */
            const uint64_t budget_ns =
                has_read_inflight ? ((spin_budget_ns > MAX_JFC_CONTINUOUS_POLL_NS) ? spin_budget_ns
                                                                                   : MAX_JFC_CONTINUOUS_POLL_NS)
                                  : spin_budget_ns;
            if (budget_ns == 0) {
                break;
            }
            if (idle_start_ns == 0) {
                idle_start_ns = ubsocket_get_timeNs();
            }
            if (((++idle_rounds & 3U) == 0U) && (ubsocket_get_timeNs() - idle_start_ns >= budget_ns)) {
                break;
            }
            /* Heavy load / shared-core: re-enable PollerCpuYield() to ease SMT contention.
             * Left off for now so the spin window keeps max poll density. */
            // PollerCpuYield();
        }

        RearmJfcs(ev_jfc, jfc_cnt);

        bool post_rearm_progress = false;
        for (uint32_t i = 0; i < jfc_cnt; ++i) {
            if (UNLIKELY(ev_jfc[i] == nullptr)) {
                continue;
            }
            auto cnt = UrmaApi::urma_poll_jfc(ev_jfc[i], POLL_BATCH_SIZE, crs);
            if (UNLIKELY(cnt < 0)) {
                UBS_VLOG_ERR("[URMA_API] poll jfc failed return: %d", cnt);
                UrmaRxReadingInflight::Reset();
                return UBS_ERROR;
            }
            if (UNLIKELY(cnt == 0)) {
                continue;
            }
            post_rearm_progress = true;
            auto result = cqe_handler_(0, cnt, crs, urma_ctx_);
#ifdef UBS_LOG_TRACE_ENABLED
            UBS_VLOG_TRACE("cqe handler processed (%d) and return %d, continue polling", cnt, result);
#else
            (void)result;
#endif
        }
        if (!post_rearm_progress) {
            break;
        }
    }
    UrmaRxReadingInflight::Reset();
    return UBS_OK;
}

/* for agg poller set */
Result UrmaAggPollerSet::VerifyOptions() noexcept
{
    if (options_.poller_count_per_context > 16L) {
        UBS_VLOG_ERR("Option poller_count_per_context(%d) is invalid, which should be <=16",
                     options_.poller_count_per_context);
        return UBS_INVALID_PARAM;
    }

    if (options_.cqe_handler == nullptr) {
        UBS_VLOG_ERR("Option cqe_handler shoule NOT be null");
        return UBS_INVALID_PARAM;
    }

    if (options_.context_pool == nullptr) {
        UBS_VLOG_ERR("Option context_pool should NOT be null");
        return UBS_INVALID_PARAM;
    }

    return UBS_OK;
}

Result UrmaAggPollerSet::Init(const ock::ubs::urma::UrmaAggPollerOptions &options) noexcept
{
    UBS_VLOG_TRACE("Enter");
    std::lock_guard<std::mutex> guard(mutex_);
    if (inited_) {
        UBS_VLOG_DEBUG("Already initialized");
        return UBS_OK;
    }

    options_ = options;
    auto result = VerifyOptions();
    if (result != UBS_OK) {
        UBS_VLOG_ERR("Failed to initialize urma agg poller set as options is invalid");
        return result;
    }

    result = CreatePollers();
    if (result != UBS_OK) {
        UBS_VLOG_ERR("Failed to create urma agg poller, result(%d)", result);
        return result;
    }

    inited_ = true;
    UBS_VLOG_TRACE("Initialized");
    return UBS_OK;
}

Result UrmaAggPollerSet::CreatePollers() noexcept
{
    /* step1: pollers_ clean */
    pollers_.clear();

    /* step2: create jfce */
    auto contexts = options_.context_pool->SortedContexts();
    for (auto ctx : contexts) {
        if (ctx == nullptr) {
            UBS_VLOG_WARN("context is null, dont create jfce for this device");
            continue;
        }

        std::vector<UrmaJfcPtr> jfc_vector;
        UrmaAggPollerPtr tmp_poller;
        /* create jfce */
        UrmaJfcePtr jfce;
        if (ctx->CreateJfce(jfce) != UBS_OK) {
            UBS_VLOG_ERR("Failed to create UrmaJfce with dev(%s) eid index(%d)", ctx->Device()->DeviceName().data(),
                         ctx->EidInfo().eid_index);
            UnInitInner();
            return UBS_ERROR;
        }
        /* create jfc */
        for (uint16_t i = 0; i < options_.poller_count_per_context; i++) {
            urma_jfc_cfg_t jfc_cfg = ctx->CreateJfcCfg(options_.jfc_depth);
            jfc_cfg.jfce = jfce->GetRawJfce();
            UrmaJfcPtr jfc;
            if (ctx->CreateJfc(jfc_cfg, options_.polling_type, jfc) != UBS_OK) {
                UBS_VLOG_ERR("Failed to create UrmaJfc with dev(%s) eid index(%d)", ctx->Device()->DeviceName().data(),
                             ctx->EidInfo().eid_index);
                UnInitInner();
                return UBS_ERROR;
            }

            jfc_vector.emplace_back(jfc);
        }
        UrmaAppPollerStartOptions start_options;
        start_options.jfce = jfce;
        start_options.handler = options_.cqe_handler;
        start_options.index = index_creator_++;
        start_options.jfcVector.swap(jfc_vector);
        start_options.busyPoll = options_.polling_type == BUSY_POLLING;
        start_options.tick_hooks = options_.tick_hooks;
        /* Only the index-0 poller needs the bounded wait and the per-cycle hook that drive
         * periodic time-page refreshes; every other poller keeps the normal (possibly
         * infinite) wait and does not call the refresh hook. Never make the wait longer than
         * an existing bounded timeout (e.g. flow control). */
        if (options_.tick_hooks.time_page_refresh_ms > 0) {
            if (start_options.index == 0) {
                const int32_t refreshMs = static_cast<int32_t>(options_.tick_hooks.time_page_refresh_ms);
                const int32_t baseMs = options_.tick_hooks.wait_timeout_ms;
                start_options.tick_hooks.wait_timeout_ms = (baseMs > 0 && baseMs < refreshMs) ? baseMs : refreshMs;
            } else {
                start_options.tick_hooks.on_poll_cycle = nullptr;
            }
        }
        if (options_.run_in_thread) {
            /* case1: for async poller, which is running in thread */
            tmp_poller = new (std::nothrow) UrmaSharedJfcAggPollerWithThread();
            if (UNLIKELY(tmp_poller == nullptr)) {
                UBS_VLOG_ERR("Failed to create agg poller for dev(%s) eid index(%d)", ctx->Device()->DeviceName().data(),
                             ctx->EidInfo().eid_index);
                UnInitInner();
                return UBS_MALLOC_FAILED;
            }
        } else {
            /*case2: for sync poller */
            tmp_poller = new (std::nothrow) UrmaDedicatedJfcAggPoller();
            if (UNLIKELY(tmp_poller == nullptr)) {
                UBS_VLOG_ERR("Failed to create agg poller for dev(%s) eid index(%d)", ctx->Device()->DeviceName().data(),
                             ctx->EidInfo().eid_index);
                UnInitInner();
                return UBS_MALLOC_FAILED;
            }
        }
        auto result = tmp_poller->Start(start_options);
        if (UNLIKELY(result != UBS_OK)) {
            UBS_VLOG_ERR("Failed to start agg poller for dev(%s) eid index(%d)", ctx->Device()->DeviceName().data(),
                         ctx->EidInfo().eid_index);
            UnInitInner();
            return UBS_ERROR;
        }
        /* emplace poller */
        pollers_.emplace(ctx->Id(), tmp_poller);
        UBS_VLOG_TRACE("Create agg poller for dev(%s) eid index(%d)", iter.first.first.c_str(), iter.first.second);
    }

    UBS_VLOG_TRACE("Init without thread finished, poller size(%d)", pollers_.size());
    return UBS_OK;
}

void UrmaAggPollerSet::Stop() noexcept
{
    std::unique_lock<std::mutex> guard(mutex_);
    /* Synchronous pollers release their JFCs and JFCEs in Stop(), during UnInit. */
    if (!inited_ || !options_.run_in_thread) {
        return;
    }

    /* Keep WakeOwners from accessing pollers while their threads are being joined. */
    decltype(pollers_) pollers;
    pollers.swap(pollers_);
    guard.unlock();
    for (const auto &item : pollers) {
        if (item.second != nullptr) {
            item.second->Stop();
        }
    }
    guard.lock();
    pollers_.swap(pollers);
}

void UrmaAggPollerSet::UnInit() noexcept
{
    UBS_VLOG_TRACE("Enter");
    /* Snapshot and clear under the lock, join the threads outside it: during a join a
     * poller thread may enter WakeOwners through a registered callback (taking this same
     * lock), and joining under the lock would deadlock. */
    std::vector<UrmaAggPollerPtr> toStop;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!inited_) {
            UBS_VLOG_DEBUG("Not initialized");
            return;
        }
        for (auto &item : pollers_) {
            if (item.second != nullptr) {
                toStop.push_back(item.second);
            }
        }
        pollers_.clear();
        inited_ = false;
    }
    for (auto &poller : toStop) {
        poller->Stop();
    }
    UBS_VLOG_TRACE("Un-initialized");
}

/* Init 失败回滚路径 (无并发方, 无需持锁)。 */
void UrmaAggPollerSet::UnInitInner() noexcept
{
    for (auto &item : pollers_) {
        if (item.second != nullptr) {
            item.second->Stop();
        }
    }
    pollers_.clear();
}

Result UrmaAggPollerSet::SelectJfc(const UrmaContextPtr &ctx, UrmaJfcPtr &out) noexcept
{
    if (UNLIKELY(ctx == nullptr)) {
        UBS_VLOG_ERR("Invalid param ctx, which is null");
        return UBS_INVALID_PARAM;
    }

    auto device_name = ctx->Device() != nullptr ? ctx->Device()->DeviceName() : "";

    std::lock_guard<std::mutex> guard(mutex_);
    auto iter = pollers_.find(ctx->Id());
    if (UNLIKELY(iter == pollers_.end())) {
        UBS_VLOG_ERR("Failed to select jfc, there is NO jfc created for context id(%d) dev(%s) eid index(%d)",
                     ctx->Id(), device_name.c_str(), ctx->EidInfo().eid_index);
        return UBS_ERROR;
    }

    if (UNLIKELY(iter->second == nullptr)) {
        UBS_VLOG_ERR("Failed to select jfc, there is NO poller created for context id(%d) dev(%s) eid index(%d)",
                     ctx->Id(), device_name.c_str(), ctx->EidInfo().eid_index);
        return UBS_ERROR;
    }

    return iter->second->SelectJfc(out);
}

} // namespace urma
} // namespace ubs
} // namespace ock
