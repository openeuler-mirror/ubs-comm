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
#ifndef UBS_COMM_URMA_POLLER_SINGLE_H
#define UBS_COMM_URMA_POLLER_SINGLE_H

#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "urma_context_pool.h"
#include "urma_socket_types.h"
#include "urma_wrapper.h"

namespace ock {
namespace ubs {
namespace urma {
/*
 * Aggregated poller, aggregate multiple jfc(s)
 */
/*
 * Poller idle-tick configuration: the poller stays unaware of upper-layer mechanisms; the
 * host injects it through the start options.
 * - wait_timeout_ms: blocking-wait timeout in milliseconds, -1 for indefinite;
 * - on_wait_timeout: invoked when the wait times out (wait returns 0), drives this
 *   thread's pending work; may be null.
 * The configuration happens before the poller threads are created - no data race.
 */
struct UrmaPollerTickHooks {
    int32_t wait_timeout_ms = -1;
    void (*on_wait_timeout)() = nullptr;
    /* Invoked once per poll cycle (busy-poll iteration, or every wait return including the
     * timeout path). Only installed on the index-0 poller by UrmaAggPollerSet::CreatePollers. */
    void (*on_poll_cycle)() = nullptr;
    /* >0: the index-0 poller uses this bounded wait timeout (ms) so on_poll_cycle also fires
     * on idle timeouts; 0 keeps the normal wait timeout for every poller. */
    uint32_t time_page_refresh_ms = 0;
};

struct UrmaAggPollerOptions {
    bool run_in_thread = false;
    UrmaJfcPollingType polling_type = EVENT_POLLING;
    uint16_t poller_count_per_context = 1;
    uint32_t jfc_depth = 16000;
    UrmaCqeHandler cqe_handler = nullptr;
    UrmaContextPoolPtr context_pool = nullptr;
    UrmaPollerTickHooks tick_hooks;

    friend std::ostream &operator<<(std::ostream &os, const UrmaAggPollerOptions &o)
    {
        os << "UrmaAggPollerOptions [run_in_thread: " << o.run_in_thread
           << ", jfc per poller: " << o.poller_count_per_context << ", jfc_depth: " << o.jfc_depth
           << ", cqe handler: " << (o.cqe_handler != nullptr) << "]";
        return os;
    }
};

struct UrmaAppPollerStartOptions {
    UrmaJfcePtr jfce;
    UrmaCqeHandler handler;
    uint16_t index = 0;
    bool busyPoll = false;
    std::vector<UrmaJfcPtr> jfcVector;
    UrmaPollerTickHooks tick_hooks;
};

class UrmaAggPoller : public Referable {
public:
    ~UrmaAggPoller() override = default;

    /**
     * @brief Start or initialize the poller with/without thread
     *
     * @param options      [in] options to be started with
     *
     * @return 0 if successful
     */
    virtual Result Start(const UrmaAppPollerStartOptions &options) noexcept = 0;

    /*
     * @brief Stop or un-initialize the poller
     */
    virtual void Stop() noexcept = 0;

    /**
     * @brief Get the jfce object
     *
     * @return jfce object
     */
    virtual UrmaJfcePtr Jfce() const noexcept = 0;

    /**
     * @brief Select an existing jfc or create a new one
     *
     * @param jfc          [in] jfc selected or created
     * @return 0 if successful
     */
    virtual Result SelectJfc(UrmaJfcPtr &jfc) noexcept = 0;

    virtual Result poll() noexcept = 0;

    virtual uint64_t ProcessedCqeCount() const noexcept
    {
        return 0;
    }

    /* This poller's execution thread id: directs cross-thread wakes to the one poller
     * thread able to process the corresponding work. Pollers running synchronously
     * (inline) return an empty id. */
    virtual std::thread::id OwnerThread() const noexcept
    {
        return std::thread::id();
    }

    /* Cross-thread wake-up: releases the blocked event wait so the post-wait work (the
     * idle-tick callback included) reruns. true = the wake landed (or none needed); false
     * = it could not be delivered, the caller must roll back and retry. Default no-op
     * (synchronous pollers are driven by their owner). Stop uses the same path. */
    virtual bool Wakeup() noexcept
    {
        return true;
    }

protected:
    /* Idle-tick hooks (see UrmaPollerTickHooks): copied from the options at Start; always nullable. */
    UrmaPollerTickHooks tick_hooks_{};
};
using UrmaAggPollerPtr = Ref<UrmaAggPoller>;

class UrmaDedicatedJfcAggPoller : public UrmaAggPoller {
public:
    ~UrmaDedicatedJfcAggPoller() override
    {
        Stop();
    }

    Result Start(const UrmaAppPollerStartOptions &options) noexcept override;

    void Stop() noexcept override;

    UrmaJfcePtr Jfce() const noexcept override;

    Result SelectJfc(UrmaJfcPtr &jfc) noexcept override;

    Result poll() noexcept override;

    uint64_t ProcessedCqeCount() const noexcept override
    {
        return processed_cqes_;
    }

private:
    UrmaJfcePtr jfce_;
    UrmaCqeHandler handler_;
    uint16_t index_ = 0;
    std::vector<UrmaJfcPtr> jfc_vector_;
    bool stopping_{false};
    std::atomic<uint64_t> seq_{0};
    uint64_t processed_cqes_{0};
};

class UrmaSharedJfcAggPollerWithThread : public UrmaAggPoller {
public:
    ~UrmaSharedJfcAggPollerWithThread() override
    {
        Stop();
    }

    Result Start(const UrmaAppPollerStartOptions &options) noexcept override;

    void Stop() noexcept override;

    UrmaJfcePtr Jfce() const noexcept override;

    Result SelectJfc(UrmaJfcPtr &jfc) noexcept override;

    Result poll() noexcept override
    {
        return UBS_OK;
    }

    std::thread::id OwnerThread() const noexcept override
    {
        return thread_.get_id();
    }

    bool Wakeup() noexcept override;

private:
    void StopInner() noexcept;

    void RunInThread() noexcept;
    void EventPoll() noexcept;
    static void RearmJfcs(urma_jfc_t **ev_jfc, uint32_t jfc_cnt) noexcept;
    Result DrainCqes(urma_jfc_t **ev_jfc, uint32_t jfc_cnt) noexcept;
    void BusyPoll() noexcept;

    /*
     * Message-triggered wakeup: a dedicated loopback jetty (jfs/jfr bound to the poller jfc) is
     * created on Start. StopInner() posts a local message through it so a completion event lands
     * on the poller jfc and releases the blocking urma_wait_jfc, replacing the former
     * signal-based interrupt (SIGUSR1 via pthread_kill). Wakeup() is the same cross-thread
     * wake channel: the loopback send consumes one pre-posted recv WR and immediately
     * re-posts one (depth stays at 1); on failure it returns false for the caller to roll
     * back and retry.
     */
    Result SetupWakeupJetty() noexcept;
    void DestroyWakeupJetty() noexcept;

private:
    UrmaJfcePtr jfce_;                   /* jfce ref */
    UrmaCqeHandler cqe_handler_;         /* callback function of  */
    uint16_t index_;                     /* index of the poller */
    bool busy_poll_ = false;             /* is busy poll or not */
    std::atomic<bool> started_{false};   /* started sign */
    std::atomic<bool> stopping_{false};  /* stop sign to stop poller thread */
    std::thread thread_;                 /* thread to call urma poll or epoll_wait */
    std::vector<UrmaJfcPtr> jfc_vector_; /* one poller contains one urma poller */
    std::atomic<uint64_t> seq_{0};
    UrmaContextPtr urma_ctx_;

    /* loopback wakeup resources */
    UrmaJettyPtr wakeup_jetty_;              /* loopback jetty bound to the poller jfc */
    urma_target_seg_t *wakeup_seg_{nullptr}; /* registered segment for the wakeup buffer */
    void *wakeup_buf_{nullptr};              /* registered buffer used as message payload */
    urma_jfr_wr_t wakeup_recv_wr_{};         /* pre-posted recv WR consumed by the wakeup send */
    urma_sge_t wakeup_recv_sge_{};           /* backing sge of the pre-posted recv WR */
    std::atomic<bool> wake_in_flight_{false}; /* a wakeup send is posted and not yet reaped by this thread */
};

class UrmaAggPollerSet : public Referable {
public:
    ~UrmaAggPollerSet() override
    {
        UnInit();
    }

    /**
     * @brief Initialize aggregated poller in async or sync mode
     * Async mode, we start background threads
     * Sync mode, we don't start background threads
     *
     * @param options      [in] options for agg poller set
     *
     * @return 0 if successful
     */
    Result Init(const UrmaAggPollerOptions &options) noexcept;

    /* Join background threads during serialized backend teardown. UnInit releases the resources. */
    void Stop() noexcept;

    /**
     * @brief Un-initialize
     */
    void UnInit() noexcept;

    /**
     * @brief Select or create jfc
     *
     * @param ctx          [in] the context that jfce and jfc on which
     * @param out          [in]
     * @return
     */
    Result SelectJfc(const UrmaContextPtr &ctx, UrmaJfcPtr &out) noexcept;

    const std::map<uint32_t, UrmaAggPollerPtr> &GetAllPollers() const noexcept
    {
        return pollers_;
    }

    /* Wake only the pollers whose execution thread (owner) matches (directed wake); if any
     * matched poller's Wakeup() fails, the whole call returns false and the caller rolls
     * back to retry. Owners with no match are not woken (the caller handles the fallback).
     * The lock-held traversal is mutually exclusive with UnInit's cleanup (UnInit joins the
     * threads outside the lock, see its implementation), ruling out dangling map access
     * during teardown. */
    bool WakeOwners(const std::vector<std::thread::id> &owners) noexcept
    {
        std::lock_guard<std::mutex> guard(mutex_);
        bool ok = true;
        bool any = false;
        for (const auto &owner : owners) {
            for (auto &pair : pollers_) {
                if (pair.second == nullptr || pair.second->OwnerThread() != owner) {
                    continue;
                }
                any = true;
                if (!pair.second->Wakeup()) {
                    ok = false;
                }
            }
        }
        return ok && any;
    }

private:
    Result CreatePollers() noexcept;
    Result VerifyOptions() noexcept;
    void UnInitInner() noexcept;

private:
    std::mutex mutex_;                             /* mutex for this class */
    bool inited_ = false;                          /* flag for initialization */
    uint16_t index_creator_ = 0;                   /* increased index for create and round-robin */
    std::map<uint32_t, UrmaAggPollerPtr> pollers_; /* context id to poller map */
    UrmaAggPollerOptions options_;                 /* create options */
};
using UrmaAggPollerSetPtr = Ref<UrmaAggPollerSet>;

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_POLLER_SINGLE_H
