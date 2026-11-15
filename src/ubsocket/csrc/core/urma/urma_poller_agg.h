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
 * Poller 空闲节拍钩子 (对齐 cqe_handler 的注册模式): poller 不感知上层机制,
 * 由宿主在启动选项中注入。两个回调均可空——空则无限期阻塞/超时无动作。
 * - wait_timeout_ms: 每轮阻塞等待前调用, 返回有界超时毫秒数, -1 为无限期;
 * - on_wait_timeout: 等待超时 (wait 返回 0) 时调用, 驱动挂起在本线程上的工作。
 * 注册发生在 poller 线程创建之前 (无数据竞争); 回调体自行查询上层实时状态。
 */
struct UrmaPollerTickHooks {
    int32_t (*wait_timeout_ms)() = nullptr;
    void (*on_wait_timeout)() = nullptr;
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
        os << "UrmaPollerOptions [run_in_thread: " << o.run_in_thread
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

    /* 本 poller 的执行线程 id: 用于把跨线程唤醒定向到唯一能处理对应工作的
     * poller 线程。同步 (内联) 运行的 poller 返回空 id。 */
    virtual std::thread::id OwnerThread() const noexcept
    {
        return std::thread::id();
    }

    /* 跨线程唤醒: 释放阻塞中的事件等待, 使其重跑等待后的工作 (含空闲节拍回调)。
     * 返回 true 表示唤醒已送达 (或无需唤醒); false 表示无法送达, 调用方须回滚
     * 重试。默认空实现 (同步 poller 由属主驱动)。Stop 走同一路径。 */
    virtual bool Wakeup() noexcept
    {
        return true;
    }

protected:
    /* 空闲节拍钩子 (见 UrmaPollerTickHooks): Start 时从选项拷贝, 恒可空。 */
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

private:
    UrmaJfcePtr jfce_;
    UrmaCqeHandler handler_;
    uint16_t index_ = 0;
    std::vector<UrmaJfcPtr> jfc_vector_;
    bool stopping_{false};
    std::atomic<uint64_t> seq_{0};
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
    Result DrainCqes(urma_jfc_t **ev_jfc, uint32_t jfc_cnt) noexcept;
    void BusyPoll() noexcept;

    /*
     * Message-triggered wakeup: a dedicated loopback jetty (jfs/jfr bound to the poller jfc) is
     * created on Start. StopInner() posts a local message through it so a completion event lands
     * on the poller jfc and releases the blocking urma_wait_jfc, replacing the former
     * signal-based interrupt (SIGUSR1 via pthread_kill). Wakeup() 同为跨线程唤醒通道:
     * 环回 send 消耗预投的 recv WR 后立即补投一个 (深度恒 1), 失败返回 false 由
     * 调用方回滚重试。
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

    /* loopback wakeup resources */
    UrmaJettyPtr wakeup_jetty_;              /* loopback jetty bound to the poller jfc */
    urma_target_seg_t *wakeup_seg_{nullptr}; /* registered segment for the wakeup buffer */
    void *wakeup_buf_{nullptr};              /* registered buffer used as message payload */
    urma_jfr_wr_t wakeup_recv_wr_{};         /* pre-posted recv WR consumed by the wakeup send */
    urma_sge_t wakeup_recv_sge_{};           /* backing sge of the pre-posted recv WR */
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

    /* 只唤醒执行线程 (owner) 命中的 poller (定向唤醒); 命中者的 Wakeup() 失败则
     * 整体返回 false, 调用方回滚重试。未命中的 owner 不唤醒 (调用方自行兜底)。
     * 持锁遍历与 UnInit 的清理互斥 (UnInit 的线程 join 在锁外, 见其实现),
     * 杜绝 teardown 期的 map 悬垂访问。 */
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
