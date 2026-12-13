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
#ifndef UBS_COMM_URMA_BACKEND_H
#define UBS_COMM_URMA_BACKEND_H

#include <atomic>
#include <mutex>
#include <vector>
#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_defines.h"
#include "common/ubsocket_obj_pool.h"
#include "core/ubsocket_socket.h"
#include "jetty/urma_jetty_pool_abstract.h"
#include "urma_alive_manager.h"
#include "urma_context_pool.h"
#include "urma_inter_buf_pool.h"
#include "urma_io_buf_pool.h"
#include "urma_poller_agg.h"
#include "urma_setting.h"
#include "urma_time_page.h"
#include "urma_wrapper.h"

namespace ock {
namespace ubs {
namespace urma {

class UrmaSocket;

class UrmaBackend {
public:
    static UrmaBackend &Instance()
    {
        static UrmaBackend instance;
        return instance;
    }

public:
    Result Init(bool initUrmaOnly = false) noexcept;
    void UnInit() noexcept;
    void StopTxAckTimer() noexcept;

    void SetLogLevel(int level) noexcept;

    Result CreateSocket(int fd, SocketProtocol t, SocketPtr &outSocket) noexcept;
    static Result CreateTxOps(SocketProtocol value, const SocketPtr &sock, DataTxOps *&ops) noexcept;
    static Result CreateRxOps(SocketProtocol value, const SocketPtr &sock, DataRxOps *&ops) noexcept;
    static Result CreateAcceptorOps(SocketProtocol value, const SocketPtr &sock, AcceptorOps *&acceptor) noexcept;
    static Result CreateConnectorOps(SocketProtocol value, const SocketPtr &sock, ConnectorOps *&connector) noexcept;

    bool GetPoolStats(UrmaPoolStats &stats) noexcept;
    int CollectIobufDump(shrink_allocator::FixedPoolDumpData &dump) noexcept;

    UrmaIoBufferPool *GetAllocator() noexcept;

    IntermediateBufPool *GetConnBufPool() noexcept;

    UrmaContextPoolPtr GetContextPoll() noexcept;

    UrmaAggPollerSetPtr GetPollerSet() noexcept;

    UrmaTimePage &GetTimePage() noexcept
    {
        return time_page_;
    }

    /* Poller cycle hook: forwards to the process-wide time page (installed on index 0 only). */
    static void TimePagePollCycle() noexcept;

    UrmaAbstractJettyPoolPtr GetJettyPool() noexcept;

    /**
     * @brief Snapshot the jetty pool status
     *
     * @param ctxs [out] one entry per pool bucket (shared pool only)
     * @param rows [out] one entry per shared data/ctrl send slot, remote_count left zero
     *
     * @return true if a snapshot was taken, false if the backend is busy or not initialized
     */
    bool GetJettyPoolStat(std::vector<UrmaJettyPoolCtxInfo> &ctxs, std::vector<UrmaJettyPoolStatRow> &rows) noexcept;

    UrmaAliveManagerPtr GetAliveManager() noexcept;

    /*
     * Pending-close hold: after PostCloseToPeer succeeds, the socket's fd has
     * been removed from ArraySet but the CLOSE WR is not yet flushed to the peer. Hold a
     * SocketPtr reference so the jetty stays alive until the CLOSE send CQE arrives
     * (or an error CQE / UnInit sweep releases it). Otherwise ~UrmaSocket would destroy
     * the jetty and flush the in-flight CLOSE WR — the peer would see an error CQE
     * (ECONNRESET) instead of the graceful EOF.
     */
    void HoldPendingClose(int fd, Socket *sock) noexcept;
    void ReleasePendingClose(int fd) noexcept;
    bool HasPendingClose(int fd) noexcept;
    void ClearPendingClose() noexcept; /* sweep all holds (UnInit safety net) */

    /*
     * Retired-fd marker: set when a URMA socket is about to leave ArraySet
     * (normal close / uninit). CQE handling uses it to tell an expected late
     * completion of an already-closed connection from a real anomaly
     * (fd reused by non-URMA socket, or fd removed without going through close).
     * Cleared when the fd number is reused by a new URMA socket.
     */
    void MarkFdRetired(int fd) noexcept;
    void ClearFdRetired(int fd) noexcept;
    bool IsFdRetired(int fd) noexcept;

    /*
     * fd placeholder: atomically swap the socket fd for a shared /dev/null via
     * dup3 so the fd number stays occupied.
     * @return true: fd taken over (original TCP socket closed by dup3, caller must
     *               NOT close the fd again); false: degraded (entry already released
     *               by a racing CQE, or dup3 failed) — caller still owns the fd.
     */
    bool TakeFdPlaceholder(int fd) noexcept;

    void RecordBrokenConn(uint64_t conn_addr_id, uint64_t conn_id) noexcept;

    uint64_t TakeBrokenConnId(uint64_t conn_addr_id) noexcept;

    void EraseBrokenConn(uint64_t conn_addr_id) noexcept;

    /* 全局单调递增连接号分配器（同步/异步建链共用，保证 conn_id 全局唯一） */
    uint64_t AllocConnId() noexcept;

    bool DropTcpRetainFd(int fd) noexcept;

private:
    void UnInitInner() noexcept;

    Result LoadUrmaApi() noexcept;
    void UnLoadUrmaApi() noexcept;

    Result InitUrma() noexcept;
    void UnInitUrma() noexcept;

    Result InitContextPool() noexcept;
    void UnInitContextPool() noexcept;

    Result InitJettyPool() noexcept;
    void UnInitJettyPool() noexcept;

    Result InitPollerSet() noexcept;
    void StopPollerSet() noexcept;
    void UnInitPollerSet() noexcept;

    Result InitIoBufPool() noexcept;
    void UnInitIoBufPool() noexcept;

    Result InitTimePage() noexcept;
    void UnInitTimePage() noexcept;

    Result InitConnBufPool() noexcept;
    void UnInitConnBufPool() noexcept;

    Result InitObjectPool() noexcept;
    void UnInitObjectPool() noexcept;

    Result InitKeepAliveManager();
    void UnInitKeepAliveManager();
    void ScheduleDeferredCloseSweep();

    Result InitDevNullFd();

    Result HandleCqe(uint32_t flags, int cr_count, urma_cr_t *cr, const UrmaContextPtr &ctx);
    void HandleErrorCqe(urma_cr_t *cr, const UrmaContextPtr &ctx);
    /* SenderCRContext.seq_no is only 30 bits; UINT32_MAX means it was not decoded from
     * user_ctx, which keeps it distinct from a legitimate 0 */
    static constexpr uint32_t INVALID_CR_SEQ_NO = UINT32_MAX;
    void TryBreakConnection(UrmaSocket &sock, const urma_cr_t &cr, bool cool_down_path,
                            uint32_t seq_no = INVALID_CR_SEQ_NO);
    void LogInvalidFd(int fd, Socket *sock, const char *site) noexcept;

private:
    /* put the hottest used variables on the head */
    UrmaIoBufferPoolPtr io_buff_pool_; /* io buffer pool */
    IntermediateBufPoolPtr conn_buf_pool_; /* global shared conn-buf send/recv arenas */
    UrmaContextPoolPtr context_pool_;  /* urma context pool */
    UrmaAggPollerSetPtr poller_set_;   /* urma poller set */
    UrmaAbstractJettyPoolPtr jetty_pool_; /* jetty pool, dedicated for now */
    UrmaAliveManagerPtr alive_manager_;  /* alive manager */
    UrmaTimePage time_page_;             /* process-wide 4K clock page shared to peers */

    /* non-hot variables */
    std::mutex mutex_;         /* mutex for things */
    bool inited_ = false;      /* init flag for whole backend */
    bool urma_inited_ = false; /* init flag for urma init */
    bool init_urma_only_ = false;
    std::atomic<bool> defer_close_sweep_enabled_{false};

    /*
     * pending-close hold registry — 无锁 fd 直接寻址, 容量与 ArraySet<Socket> 对齐。
     * 1000+ 并发 close 下, 任何共享互斥锁(单锁或分片锁)都会因抢锁排队 + 过载时 futex
     * 唤醒的调度延迟产生毫秒级长尾; 本表每个 fd 一个独立槽位, Hold/Has/Take/Release 全部
     * 原子操作完成, 无锁、无 malloc、无等待。同一 fd 的访问者只有 close 线程(生产者)与
     * poller 线程(Release 消费者), 引用计数借用 ArraySet 同款 IncreaseRef/DecreaseRef。
     */
    struct PendingCloseSlot {
        std::atomic<Socket *> sock{nullptr};
        std::atomic<bool> placeholder_taken{false};
        std::atomic<bool> retired{false}; /* fd 已进入关闭流程，允许晚到 CQE 降级 */
    };

    /* 首次使用时懒分配(一次): 槽位数组 + 容量; 分配失败保持 nullptr, 各操作安全降级为 no-op */
    std::atomic<PendingCloseSlot *> pending_close_slots_{nullptr};
    std::atomic<uint32_t> pending_close_capacity_{0};
    std::once_flag pending_close_once_;
    void EnsurePendingCloseRegistry() noexcept;

    std::mutex broken_conn_mutex_;                   /* guards broken_conns_ */
    std::map<uint64_t, uint64_t> broken_conns_{};    /* peer addr id -> last broken conn_id */
    int dev_null_fd_ = -1; /* file descriptor point to linux /dev/null device */
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_BACKEND_H
