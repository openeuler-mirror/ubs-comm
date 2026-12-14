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
#include "urma_backend.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <memory>

#include "fc/urma_fc_event_adapter.h"
#include "fc/urma_fc_rx_credit_limiter.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_config.h"
#include "jetty/urma_jetty_pool_abstract.h"
#include "jetty/urma_jetty_pool_house_keeper.h"
#include "jetty/urma_jetty_pool_shared.h"
#include "jetty/urma_target_jetty_table.h"
#include "tx_rx/urma_data_rx_inflight.h"
#include "tx_rx/urma_data_rx_ops.h"
#include "tx_rx/urma_data_tx_ops.h"
#include "under_api/dl_api.h"
#include "under_api/dl_libc_api.h"
#include "urma_jetty_path_pool.h"
#include "urma_periodic_manager.h"
#include "urma_resource_reaper.h"
#include "urma_socket.h"
#include "urma_socket_acceptor_ops.h"
#include "urma_socket_connector_ops.h"
#include "urma_wrapper.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {

/* Shared conn-buf arena geometry: one page per (jfr x conn-buf count) slot. Both the io pool
 * (which must pre-reserve enough direct memory for the unified arena) and the conn-buf pool use
 * this so they always agree on the arena size. */
struct ConnBufGeometry {
    uint32_t healthy_ctxs = 0;
    uint32_t jetties_per_ctx = 0;
    uint64_t actual_jetties = 0;
    uint32_t pages_per_recv_jetty = 0;
    uint32_t prefill_depth = 0;
    /* Unified conn-buf pool page count (send+recv already combined in pages_per_recv_jetty). */
    uint32_t total_pages = 0;
};

Result CalcConnBufGeometry(const UrmaContextPoolPtr &context_pool, ConnBufGeometry &geo) noexcept
{
    for (const auto &ctx : context_pool->SortedContexts()) {
        if (ctx != nullptr && !ctx->IsBadPort()) {
            ++geo.healthy_ctxs;
        }
    }
    const uint32_t requested_jetties = UrmaSetting::UBS_JETTY_POOL_SHARED_RX_COUNT;
    geo.pages_per_recv_jetty = UrmaSetting::UBS_CONN_SHARED_BUF_PAGE_COUNT;
    if (UNLIKELY(geo.healthy_ctxs == 0 || requested_jetties == 0 || geo.pages_per_recv_jetty == 0 ||
                 geo.pages_per_recv_jetty > URMA_MAX_JFC_DEPTH)) {
        return UBS_INVALID_PARAM;
    }
    /* Shared jetty pool picks max(1, shared_rx_count / ctx_count) jfrs per healthy ctx; the
     * arena must cover that actual total, not the requested total (they differ when
     * shared_rx_count is smaller than the ctx count or is not divisible by it). */
    geo.jetties_per_ctx = std::max(1U, requested_jetties / geo.healthy_ctxs);
    geo.actual_jetties = static_cast<uint64_t>(geo.jetties_per_ctx) * geo.healthy_ctxs;
    const uint64_t base_pages = geo.actual_jetties * geo.pages_per_recv_jetty; /* total send+recv pages per jfr */
    /* 2K conn-buf pages; pages_per_recv_jetty already covers both directions, so the unified pool is exactly
     * base_pages. UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT (default 75%) per jfr is pre-posted for RX, the rest
     * is the SEND cap. */
    uint64_t align = SIZE_1M / UrmaSetting::URMA_CONN_SHARED_BUF_PAGE_SIZE;
    if (UNLIKELY(align == 0U || (align % allocator::STATIC_ALLOC_GC_BATCH_SIZE) != 0U)) {
        align *= allocator::STATIC_ALLOC_GC_BATCH_SIZE;
    }
    const uint64_t total_pages = ((base_pages + align - 1U) / align) * align;
    if (UNLIKELY(total_pages > (1U << URMA_CONN_BUF_PAGE_INDEX_BITS))) {
        return UBS_INVALID_PARAM;
    }
    geo.prefill_depth = CalcConnBufRxPrefillDepth(geo.pages_per_recv_jetty, URMA_MAX_JFC_DEPTH);
    geo.total_pages = static_cast<uint32_t>(total_pages);
    return UBS_OK;
}

void RefillPoolRecvWr(ReceiverCRContext recv_ctx) noexcept
{
    if (recv_ctx.with_buf.use_buf == 0) {
        return;
    }
    auto *pool = UrmaBackend::Instance().GetConnBufPool();
    if (pool == nullptr) {
        return;
    }
    auto abstract_pool = UrmaBackend::Instance().GetJettyPool();
    auto *shared_pool = abstract_pool != nullptr ? RefStaticCastToRaw<UrmaSharedJettyPool>(abstract_pool) : nullptr;
    if (shared_pool == nullptr ||
        !shared_pool->RepostRecvPage(recv_ctx.with_buf.jfr_index, recv_ctx.with_buf.buf_index)) {
        pool->FreeBuf(BufDirection::RECV, recv_ctx.with_buf.buf_index);
    }
}
} // namespace

void UrmaLog(int level, char *message)
{
    /*
    URMA_VLOG_LEVEL_EMERG = 0,
    URMA_VLOG_LEVEL_ALERT = 1,
    URMA_VLOG_LEVEL_CRIT = 2,
    URMA_VLOG_LEVEL_ERR = 3,
    URMA_VLOG_LEVEL_WARNING = 4,
    URMA_VLOG_LEVEL_NOTICE = 5,
    URMA_VLOG_LEVEL_INFO = 6,
    URMA_VLOG_LEVEL_DEBUG = 7,
    URMA_VLOG_LEVEL_MAX = 8,
    */
    auto new_level = URMA_VLOG_LEVEL_DEBUG - level;
    if (new_level <= LogLevel::LEVEL_ERR) {
        UBS_LOG_STREAM_RAW(new_level, message);
    } else {
        static const char *OTHER_LEVEL[] = {"EMERG", "ALERT", "CRIT"};
        constexpr uint32_t otherLevelSize = sizeof(OTHER_LEVEL) / sizeof(OTHER_LEVEL[0]);
        /* 显式无符号转换: 负数 level 取模后索引仍落在 [0, otherLevelSize) 内 */
        UBS_LOG_STREAM_RAW(LogLevel::LEVEL_ERR,
                           OTHER_LEVEL[static_cast<uint32_t>(level) % otherLevelSize] << ", " << message);
    }
}

urma_vlog_level_t UrmaGetLogLevel()
{
    return static_cast<urma_vlog_level_t>(URMA_VLOG_LEVEL_DEBUG - Logger::Instance().GetLogLevel());
}

Result UrmaBackend::Init(bool initUrmaOnly) noexcept
{
    std::lock_guard<std::mutex> locker(mutex_);
    if (inited_) {
        UBS_SLOG_ERR("The URMA backend is already initialized, so this Init call is ignored and returns success; "
                     "avoid duplicate init from callers.");
        return UBS_OK;
    }

    init_urma_only_ = initUrmaOnly;

    /* step0: init setting */
    UrmaSetting::Init();
    SocketBase::InitDeferCloseRegistry();

    if (InitDevNullFd() != UBS_OK) {
        UBS_SLOG_ERR("Backend initialization failed because the /dev/null placeholder fd could not be opened, so URMA "
                     "cannot start; fix devnull access before retrying Init.");
        return UBS_ERROR;
    }

    Result result = UBS_OK;
    /*
     * Urma core may already be up when Init(true) ran first; skip the load/init steps so a
     * following full Init() only builds the upper layers instead of re-initializing urma.
     */
    if (!urma_inited_) {
        /* step1: load urma api */
        result = LoadUrmaApi();
        if (UNLIKELY(result != UBS_OK)) {
            UnInitInner();
            UBS_SLOG_ERR("Backend initialization failed because loading the URMA API library failed, so teardown ran "
                         "and Init returns an error; verify URMA is installed and loadable.");
            return UBS_ERROR;
        }

        /* step2: init urma core */
        result = InitUrma();
        if (UNLIKELY(result != UBS_OK)) {
            UnInitInner();
            UBS_SLOG_ERR("Backend initialization failed because URMA core init failed, so teardown ran and Init "
                         "returns an error; check URMA device/driver state and prior InitUrma logs.");
            return UBS_ERROR;
        }
    }

    if (!initUrmaOnly) {
        /* step2.5: RX flow control - the mode arbitration and the one-shot limiter Init
         * (switch/limit/hooks/gate) are encapsulated in the adapter's Init. Must precede
         * step4 starting the poller threads: the poller's idle-tick snapshot and the
         * limiter's plain-member writes both depend on this order; afterwards these values
         * are read-only. */
        UrmaFcEventAdapter::Init();

        /* step3: init context pool */
        result = InitContextPool();
        if (UNLIKELY(result != UBS_OK)) {
            UnInitInner();
            UBS_SLOG_ERR("Backend initialization failed because the URMA context pool could not be initialized, so "
                         "teardown ran and Init returns an error; check device configuration and earlier pool logs.");
            return UBS_ERROR;
        }

        /* step3.5: init the cross-process time page before the poller threads start; the updater
         * poller writes into it. Failure only disables the feature, never the whole backend. */
        (void)InitTimePage();

        /* step4: init poller pool for cqe */
        result = InitPollerSet();
        if (UNLIKELY(result != UBS_OK)) {
            UnInitInner();
            UBS_SLOG_ERR("Backend initialization failed because the URMA poller set could not be initialized, so "
                         "teardown ran and Init returns an error; check poller settings and context pool health.");
            return UBS_ERROR;
        }

        /* step5: init io buffer pool and allocator */
        result = InitIoBufPool();
        if (UNLIKELY(result != UBS_OK)) {
            UnInitInner();
            UBS_SLOG_ERR("Backend initialization failed because the IO buffer pool could not be initialized, so "
                         "teardown ran and Init returns an error; check buffer pool sizing and memory.");
            return UBS_ERROR;
        }

        /* step5.5: init global shared conn-buf arenas (2K pages) */
        result = InitConnBufPool();
        if (UNLIKELY(result != UBS_OK)) {
            UnInitInner();
            UBS_VLOG_ERR("Failed to initialize backend as init conn-buf pool failed");
            return UBS_ERROR;
        }

        /* step6: init jetty pool with shared mode or dedicated mode */
        result = InitJettyPool();
        if (UNLIKELY(result != UBS_OK)) {
            UnInitInner();
            UBS_SLOG_ERR("Backend initialization failed because the jetty pool could not be initialized, so teardown "
                         "ran and Init returns an error; check jetty pool mode and context/poller readiness.");
            return UBS_ERROR;
        }

        /* step7: init object pool */
        result = InitObjectPool();
        if (UNLIKELY(result != UBS_OK)) {
            UnInitInner();
            UBS_SLOG_ERR("Backend initialization failed because the object pool could not be initialized, so teardown "
                         "ran and Init returns an error; check object pool configuration and memory.");
            return UBS_ERROR;
        }

        /* step8: init keep-alive manager */
        result = InitKeepAliveManager();
        if (UNLIKELY(result != UBS_OK)) {
            UnInitInner();
            UBS_SLOG_ERR("Backend initialization failed because the keep-alive manager could not be initialized, so "
                         "teardown ran and Init returns an error; check keepalive settings and memory.");
            return UBS_ERROR;
        }
        /* step7.5: 预热 pending-close 无锁注册表(65K 槽位零初始化耗时毫秒级), 移出 close 热路径 */
        EnsurePendingCloseRegistry();

        /* step8: start the dedicated resource reaper. Socket teardown detaches jetty/jfr/jfs and
         * submits them here instead of destroying inline on the upper layer's (brpc worker) thread. */
        UrmaResourceReaper::Instance().Start();
        defer_close_sweep_enabled_.store(true);
        ScheduleDeferredCloseSweep();

        /* step8.5: the adapter takes the poller set by strong reference (after
         * InitPollerSet the set is ready) and never clears it afterwards; teardown is
         * covered by the active_ gate. */
        UrmaFcEventAdapter::AttachPollerSet(poller_set_);

        if (UrmaSetting::UBS_TX_ACK_TIMEOUT_MS != 0 &&
            PeriodicManager::Instance().Start(UrmaSetting::UBS_TX_ACK_TIMEOUT_MS) != UBS_OK) {
            UnInitInner();
            return UBS_ERROR;
        }

        /* only a full init (context/poller/jetty/object pools) marks the backend usable */
        inited_ = true;
    }

    return UBS_OK;
}

void UrmaBackend::UnInit() noexcept
{
    std::lock_guard<std::mutex> locker(mutex_);
    if (!inited_) {
        UBS_VLOG_DEBUG("Not initialized");
        return;
    }

    PeriodicManager::Instance().Stop();

    ClearPendingClose();

    UnInitKeepAliveManager();

    UnInitInner();

    inited_ = false;
    UBS_VLOG_DEBUG("Un-initialized");
}

void UrmaBackend::StopTxAckTimer() noexcept
{
    std::lock_guard<std::mutex> locker(mutex_);
    PeriodicManager::Instance().Stop();
}

void UrmaBackend::UnInitInner() noexcept
{
    defer_close_sweep_enabled_.store(false);
    if (dev_null_fd_ >= 0) {
        LibcApi::close(dev_null_fd_);
        dev_null_fd_ = -1;
    }
    /* Close the flow-control gate first, so credit returns during teardown early-exit
     * before calling back into the socket layer. */
    UrmaFcEventAdapter::UnInit();

    /*
     * Drain deferred socket resource destruction FIRST, while urma api/context/jetty/allocator
     * are still alive. Socket destructors (e.g. from ArraySet::ReleaseAll / ClearPendingClose)
     * only detach resources and enqueue them; the actual delete jetty/jfr/jfs happens here.
     */
    UrmaResourceReaper::Instance().Stop();
    SocketBase::UninitDeferCloseRegistry();

    /* do reverse step with init; upper layers exist only after a full (non urma-only) init */
    if (!init_urma_only_) {
        UnInitKeepAliveManager();
        StopPollerSet();
        /* Release the Jetty pool while the poller's JFCs and JFCEs are still alive. */
        UnInitJettyPool();
        UnInitPollerSet();

        UnInitObjectPool();

        UnInitConnBufPool();
        UnInitIoBufPool();
        g_zcopy_allocator = nullptr;

        /* Stop writing the time page before the contexts it is registered on go away. */
        UnInitTimePage();

        /* Must run before UnInitContextPool(): the table holds UrmaContext references taken
         * from the context pool. */
        UrmaTargetJettyTable::Instance().RemoveAndUnimportAll();

        UnInitContextPool();
    }

    UrmaContext::ClearAllContexts();

    UnInitUrma();

    UnLoadUrmaApi();
}

Result UrmaBackend::LoadUrmaApi() noexcept
{
    auto result = DlApi::Load(LOAD_URMA);
    if (result != UBS_OK) {
        UBS_SLOG_ERR("Loading the URMA API shared library failed, so URMA features are unavailable until load "
                     "succeeds; check library path and installation. ( result=" << result << " )");
        return result;
    }

    UBS_VLOG_DEBUG("urma api loaded");

    return UBS_OK;
}

void UrmaBackend::UnLoadUrmaApi() noexcept
{
    DlApi::UnLoad(LOAD_URMA);

    UBS_VLOG_DEBUG("urma api unloaded");
}

Result UrmaBackend::InitDevNullFd()
{
    dev_null_fd_ = LibcApi::open("/dev/null", O_RDWR | O_CLOEXEC);
    if (dev_null_fd_ < 0) {
        UBS_SLOG_ERR("Opening /dev/null for the socket placeholder failed, so backend init cannot continue; check "
                     "permissions and fd limits. ( errno=" << errno << ", err=" << strerror(errno) << " )");
        return UBS_ERROR;
    }
    return UBS_OK;
}

void UrmaBackend::ScheduleDeferredCloseSweep()
{
    constexpr auto interval = std::chrono::seconds(1);
    constexpr uint64_t timeoutNs = static_cast<uint64_t>(UrmaSetting::URMA_DEFER_CLOSE_TIMEOUT_SEC) * UBSOCKET_S_TO_NS;
    UrmaResourceReaper::Instance().SubmitPeriodic(
        [this]() {
            if (!defer_close_sweep_enabled_.load()) {
                return;
            }
            const uint64_t now = ubsocket_get_timeNs();
            SocketBase::RealCloseSocketBefore(now > timeoutNs ? now - timeoutNs : 0);
        },
        interval);
}

Result UrmaBackend::InitKeepAliveManager()
{
    auto tmp_alive_manager = MakeRef<UrmaAliveManager>();
    if (tmp_alive_manager == nullptr) {
        UBS_SLOG_ERR("Allocating the URMA keep-alive manager object failed, probably due to out-of-memory, so Init "
                     "returns an error; check system memory pressure.");
        return UBS_ERROR;
    }

    UrmaAliveConf conf;
    conf.keepalive_time = UrmaSetting::UBS_KEEPALIVE_TIME;
    conf.keepalive_intvl = UrmaSetting::UBS_KEEPALIVE_INTVL;
    conf.keepalive_probes = UrmaSetting::UBS_KEEPALIVE_PROBES;
    Result result = tmp_alive_manager->Init(conf);
    if (result != UBS_OK) {
        UBS_SLOG_ERR("Initializing the URMA keep-alive manager failed, so Init returns an error; check keepalive "
                     "configuration and URMA health. ( result=" << result << " )");
        return result;
    }

    alive_manager_ = tmp_alive_manager;

    return UBS_OK;
}

Result UrmaBackend::InitUrma() noexcept
{
    UBS_VLOG_DEBUG("enter");

    /* register log function before urma init, so that init logs can be captured */
    auto result = UrmaApi::urma_register_log_func(UrmaLog);
    if (result != URMA_SUCCESS) {
        UBS_SLOG_WARN("Registering the URMA log callback failed, so URMA may log without UBSocket routing; init "
                      "continues but URMA diagnostics may be limited. ( result=" << result << " )");
    }

    /* set log level */
    UrmaApi::urma_log_set_level(UrmaGetLogLevel());

    /* init urma */
    urma_init_attr_t init_attr;
    bzero(&init_attr, sizeof(init_attr));
    result = UrmaApi::urma_init(&init_attr);
    if (result != 0) {
        errno = UrmaErrnoConverter::Convert(result, UrmaApiGroup::UAG_LIFECYCLE);
        UBS_SLOG_ERR("URMA core urma_init failed, so URMA backend startup cannot proceed; check driver/device state and mapped errno. ( result=" << result << ", errno=" << errno << " )");
        return result;
    }

    urma_inited_ = true;

    UBS_VLOG_DEBUG("Init urma succesfully, urma log level %d", UrmaGetLogLevel());
    return UBS_OK;
}

void UrmaBackend::UnInitUrma() noexcept
{
    if (!urma_inited_) {
        return;
    }

    UrmaApi::urma_uninit();
    urma_inited_ = false;
}

void UrmaBackend::UnInitKeepAliveManager()
{
    if (alive_manager_ != nullptr) {
        alive_manager_->UnInit();
        alive_manager_ = nullptr;
    }
}

Result UrmaBackend::InitContextPool() noexcept
{
    auto tmp_context_pool = MakeRef<UrmaContextPool>();
    if (tmp_context_pool == nullptr) {
        UBS_SLOG_ERR("Allocating the URMA context pool object failed, probably due to out-of-memory, so Init returns "
                     "an error; check system memory.");
        return UBS_ERROR;
    }

    /* add dev and eid index
     * case1: if dev name and eid index if set in ENV
     * case2: if not set in ENV, get first available dev
     */
    Result result = UBS_OK;
    if (!UrmaSetting::UBS_DEV_NAME.empty()) {
        result = tmp_context_pool->AddEidIndex(UrmaSetting::UBS_DEV_NAME, UrmaSetting::UBS_DEV_EID_INDEX);
    } else {
        result = tmp_context_pool->AutoAddEidIndex(false);
    }

    if (result != UBS_OK) {
        UBS_SLOG_ERR("Adding the configured URMA device to the context pool failed, so Init returns an error; check "
                     "UBS_DEV_NAME/EID settings and device visibility. ( result=" << result << " )");
        return result;
    }

    /* create context in context pool */
    result = tmp_context_pool->Init();
    if (result != UBS_OK) {
        UBS_SLOG_ERR("Initializing the URMA context pool failed, so Init returns an error; check device add logs and "
                     "URMA context creation. ( result=" << result << " )");
        return result;
    }

    /* set object to member variables */
    context_pool_ = tmp_context_pool;

    return UBS_OK;
}

void UrmaBackend::UnInitContextPool() noexcept
{
    /* un-init context pool */
    if (context_pool_ != nullptr) {
        context_pool_->UnInit();
        context_pool_ = nullptr;
    }
}

Result UrmaBackend::InitJettyPool() noexcept
{
    if (context_pool_ == nullptr) {
        UBS_SLOG_ERR("The context pool was not initialized before jetty pool setup, so jetty Init is aborted; ensure "
                     "InitContextPool ran successfully first.");
        return UBS_ERROR;
    }

    UrmaJettyPoolOptions options;
    options.context_pool = context_pool_;
    options.poller_set = poller_set_;
    options.jfs_depth = CalcJfsDepthOf(UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB * 1024U);
    options.jfr_depth = CalcJfrDepthOf(UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB * 1024U);

    UrmaJettyType pool_type = JETTY_TYPE_DEDICATED;
    if (UrmaSetting::UBS_JETTY_POOL_MODE == JETTY_TYPE_SHARED) {
        if (UrmaTransModeOf(UrmaSetting::UBS_TRANS_MODE) == URMA_TM_RC) {
            UBS_SLOG_WARN("URMA_TM_RC requires a dedicated jetty pool, so UBS_JETTY_POOL_MODE=shared is ignored and "
                          "dedicated mode is used; adjust env if shared mode was intended.");
        } else {
            pool_type = JETTY_TYPE_SHARED;
            options.init_jetty_count = static_cast<uint16_t>(UrmaSetting::UBS_JETTY_POOL_SHARED_TX_COUNT);
            options.max_jetty_count = static_cast<uint16_t>(UrmaSetting::UBS_JETTY_POOL_SHARED_TX_COUNT);
            options.shared_rx_count = UrmaSetting::UBS_JETTY_POOL_SHARED_RX_COUNT;
            options.jfs_depth = UrmaSetting::UBS_JETTY_POOL_SHARED_TX_DEPTH;
            options.jfr_depth =
                UrmaSetting::UBS_CONN_SHARED_BUF_ENABLE ?
                    CalcConnBufRxPrefillDepth(UrmaSetting::UBS_CONN_SHARED_BUF_PAGE_COUNT, URMA_MAX_JFC_DEPTH) :
                    URMA_MAX_JFC_DEPTH;
            options.conn_buf_pool = conn_buf_pool_.Get();
        }
    }

    auto tmp_jetty_pool = UrmaAbstractJettyPool::CreatePool(0, pool_type, 0);
    if (tmp_jetty_pool == nullptr) {
        UBS_SLOG_ERR("Creating the URMA jetty pool object failed, probably due to out-of-memory, so Init returns an "
                     "error; check memory and jetty pool type.");
        return UBS_ERROR;
    }

    auto result = tmp_jetty_pool->Init(options);
    if (result != UBS_OK) {
        UBS_SLOG_ERR("Initializing the URMA jetty pool failed, so Init returns an error; check jetty counts, depths, "
                     "and context/poller readiness. ( result=" << result << " )");
        return UBS_ERROR;
    }

    jetty_pool_ = tmp_jetty_pool;
    return UBS_OK;
}

void UrmaBackend::UnInitJettyPool() noexcept
{
    if (jetty_pool_ != nullptr) {
        jetty_pool_->UnInit();
        jetty_pool_ = nullptr;
    }
}

Result UrmaBackend::InitPollerSet() noexcept
{
    if (context_pool_ == nullptr) {
        UBS_SLOG_ERR("The context pool was not initialized before poller setup, so poller Init is aborted; run "
                     "InitContextPool successfully before InitPollerSet.");
        return UBS_ERROR;
    }

    auto tmp_poller_set = MakeRef<UrmaAggPollerSet>();
    if (tmp_poller_set == nullptr) {
        UBS_SLOG_ERR("Creating the URMA poller set object failed, probably due to out-of-memory, so Init returns an "
                     "error; check system memory.");
        return UBS_ERROR;
    }

    UrmaAggPollerOptions options;
    options.context_pool = context_pool_;
    options.run_in_thread = UrmaSetting::UBS_EPOLL_MODE == POLLER;
    options.polling_type = UrmaSetting::UBS_POLLER_BUSY_POLLING ? BUSY_POLLING : EVENT_POLLING;
    options.poller_count_per_context = UrmaSetting::UBS_POLLER_COUNT;
    options.jfc_depth = UrmaSetting::UBS_POLLER_CQ_DEPTH;
    options.cqe_handler = std::bind(&UrmaBackend::HandleCqe, this, std::placeholders::_1, std::placeholders::_2,
                                    std::placeholders::_3, std::placeholders::_4);
    /* Flow-control idle tick: the limiter Init finished at step2.5, so the wait timeout is
     * decided
     * at startup; the timeout-action callback registers before the poller threads exist -
     * no data race. */
    options.tick_hooks.wait_timeout_ms = UrmaFcEventAdapter::GetPollerWaitTimeoutMs();
    options.tick_hooks.on_wait_timeout = &UrmaFcEventAdapter::PollerWaitTimeoutTick;
    /* Time page: index-0 poller refreshes the clock at least once per refresh interval; the
     * bounded wait timeout is applied only to that poller in UrmaAggPollerSet::CreatePollers. */
    if (time_page_.Enabled()) {
        options.tick_hooks.on_poll_cycle = &UrmaBackend::TimePagePollCycle;
        options.tick_hooks.time_page_refresh_ms = UrmaTimePage::RefreshIntervalMs();
    }

    auto result = tmp_poller_set->Init(options);
    if (result != UBS_OK) {
        UBS_SLOG_ERR("Initializing the URMA poller set failed, so completion polling cannot start; check poller "
                     "options, thread limits, and context pool. ( result=" << result << " )");
        return UBS_ERROR;
    }
    poller_set_ = tmp_poller_set;
    return UBS_OK;
}

void UrmaBackend::StopPollerSet() noexcept
{
    if (poller_set_ != nullptr) {
        poller_set_->Stop();
    }
}

void UrmaBackend::UnInitPollerSet() noexcept
{
    if (poller_set_ == nullptr) {
        return;
    }
    poller_set_->UnInit();
}

Result UrmaBackend::InitIoBufPool() noexcept
{
    if (context_pool_ == nullptr) {
        UBS_SLOG_ERR("The context pool was not initialized before IO buffer pool setup, so IO buffer Init is aborted; "
                     "ensure InitContextPool completed first.");
        return UBS_ERROR;
    }

    auto tmp_io_buf_pool = MakeRef<UrmaIoBufferPool>();
    if (tmp_io_buf_pool == nullptr) {
        UBS_SLOG_ERR("Creating the URMA IO buffer pool object failed, probably due to out-of-memory, so Init returns an "
                     "error; check buffer settings and memory.");
        return UBS_ERROR;
    }

    allocator::FixedAllocatorOptions options;
    options.pool_space_size_gb = UrmaSetting::UBS_BUF_POOL_SPACE_SIZE;
    options.block_size_mb =
        UrmaSetting::UBS_BUF_SHRINK_MODE == BufShrinkMode::ENABLED ? shrink_allocator::BLOCK_SIZE_MB_FALLBACK : 16;

    /* Shared conn-buf reserves one combined send+recv arena out of the direct pool, one page per
     * (jfr x conn-buf count) slot. The arena is carved from whole blocks, so pre-size the direct
     * pool to cover the arena (= ceil(arena / block) blocks) and avoid expansion during setup. */
    const bool shared_conn_buf = UrmaSetting::UBS_CONN_SHARED_BUF_ENABLE &&
                                 UrmaSetting::UBS_JETTY_POOL_MODE == JETTY_TYPE_SHARED;
    if (shared_conn_buf) {
        ConnBufGeometry geo;
        if (CalcConnBufGeometry(context_pool_, geo) == UBS_OK) {
            const uint64_t arena_bytes =
                static_cast<uint64_t>(UrmaSetting::URMA_CONN_SHARED_BUF_PAGE_SIZE) * geo.total_pages;
            const uint64_t block_bytes = static_cast<uint64_t>(options.block_size_mb) * SIZE_1M;
            const uint64_t chunks = (arena_bytes + block_bytes - 1) / block_bytes;
            const uint64_t reserved_bytes = chunks * block_bytes;
            const uint64_t direct_mb = (reserved_bytes + SIZE_1M - 1) / SIZE_1M;
            UrmaSetting::UBS_BUF_DIRECT_INIT_SIZE_MB = static_cast<uint32_t>(direct_mb);
            UBS_VLOG_INFO("Shared conn-buf pre-reserves %llu MiB direct memory for the arena",
                          static_cast<unsigned long long>(direct_mb));
        }
    }

    /* Shared conn-buf takes every direct block at startup: disable the direct pool's async expansion. */
    options.direct_async_expand = !shared_conn_buf;
    UBS_VLOG_INFO("Direct pool async expansion %s (shared_conn_buf=%d)",
                  options.direct_async_expand ? "enabled" : "disabled", shared_conn_buf ? 1 : 0);

    /* Round startup capacity up to whole blocks, with a minimum of one block. */
    const auto deriveBlockCount = [](uint32_t sizeMb, uint16_t blockSizeMb) -> uint16_t {
        const uint32_t blocks = (sizeMb + blockSizeMb - 1) / blockSizeMb;
        return static_cast<uint16_t>(blocks == 0 ? 1 : blocks);
    };
    options.init_block_count = deriveBlockCount(UrmaSetting::UBS_BUF_INIT_SIZE_MB, options.block_size_mb);
    options.mini_block_size_kb = 64;
    options.async_expand = UrmaSetting::UBS_BUF_ASYNC_EXPAND;
    options.init_direct_block_count = deriveBlockCount(UrmaSetting::UBS_BUF_DIRECT_INIT_SIZE_MB, options.block_size_mb);

    auto result = tmp_io_buf_pool->init(options, context_pool_);
    if (result != UBS_OK) {
        UBS_SLOG_ERR("Initializing the URMA IO buffer pool failed, so zero-copy buffers are unavailable; check pool "
                     "sizing, shrink mode, and context pool. ( result=" << result << " )");
        return UBS_ERROR;
    }

    io_buff_pool_ = tmp_io_buf_pool;
    g_zcopy_allocator = io_buff_pool_.Get();

    return UBS_OK;
}

Result UrmaBackend::InitConnBufPool() noexcept
{
    if (context_pool_ == nullptr) {
        UBS_VLOG_ERR("No context_pool_ set, probably not init context pool");
        return UBS_ERROR;
    }
    if (!UrmaSetting::UBS_CONN_SHARED_BUF_ENABLE || UrmaSetting::UBS_JETTY_POOL_MODE != JETTY_TYPE_SHARED) {
        UBS_VLOG_DEBUG("Shared conn-buf mode is disabled or the jetty pool is dedicated, skip conn-buf pool init");
        return UBS_OK;
    }

    auto pool = MakeRef<IntermediateBufPool>();
    if (UNLIKELY(pool == nullptr)) {
        UBS_VLOG_ERR("Failed to create conn-buf pool, probably out of memory");
        return UBS_MALLOC_FAILED;
    }
    ConnBufGeometry geo;
    auto result = CalcConnBufGeometry(context_pool_, geo);
    if (UNLIKELY(result != UBS_OK)) {
        UBS_VLOG_ERR("Invalid shared conn-buf geometry, ctx(%u) jetties(%u) pages_per_recv_jetty(%u)", geo.healthy_ctxs,
                     UrmaSetting::UBS_JETTY_POOL_SHARED_RX_COUNT, UrmaSetting::UBS_CONN_SHARED_BUF_PAGE_COUNT);
        return result;
    }
    UBS_VLOG_INFO("Shared conn-buf geometry: ctx(%u) jfr/ctx(%u) total jfr(%llu) total_pages(%u) prefill_depth(%u) "
                  "pages_per_recv_jetty(%u)",
                  geo.healthy_ctxs, geo.jetties_per_ctx, static_cast<unsigned long long>(geo.actual_jetties),
                  geo.total_pages, geo.prefill_depth, geo.pages_per_recv_jetty);
    result = pool->Init(static_cast<uint16_t>(UrmaSetting::URMA_CONN_SHARED_BUF_PAGE_SIZE / SIZE_1K), geo.total_pages,
                        io_buff_pool_);
    if (UNLIKELY(result != UBS_OK)) {
        UBS_VLOG_ERR("Failed to init conn-buf pool, result %d", result);
        return result;
    }
    conn_buf_pool_ = pool;
    return UBS_OK;
}

void UrmaBackend::UnInitConnBufPool() noexcept
{
    if (conn_buf_pool_ != nullptr) {
        conn_buf_pool_->UnInit();
        conn_buf_pool_ = nullptr;
    }
}

void UrmaBackend::UnInitIoBufPool() noexcept
{
    if (io_buff_pool_ != nullptr) {
        io_buff_pool_->un_init();
        io_buff_pool_ = nullptr;
    }
}

Result UrmaBackend::InitTimePage() noexcept
{
    if (!UrmaSetting::UBS_TIME_PAGE_ENABLE || UrmaSetting::UBS_EPOLL_MODE != POLLER) {
        UBS_VLOG_INFO("URMA time page disabled (enable=%d, mode=%s)", UrmaSetting::UBS_TIME_PAGE_ENABLE ? 1 : 0,
                      UrmaSetting::UBS_EPOLL_MODE == POLLER ? "poller" : "epoll");
        return UBS_OK;
    }
    if (context_pool_ == nullptr) {
        UBS_SLOG_ERR("The time page cannot start before the context pool is initialized, so the feature stays "
                     "disabled; verify backend init order.");
        return UBS_ERROR;
    }
    /* A registration failure only disables the feature; callers see ENOTSUP from ReadPeerTime. */
    (void)time_page_.Init(context_pool_);
    return UBS_OK;
}

void UrmaBackend::UnInitTimePage() noexcept
{
    time_page_.UnInit();
}

void UrmaBackend::TimePagePollCycle() noexcept
{
    Instance().time_page_.OnPollCycle();
}

void UrmaBackend::SetLogLevel(int level) noexcept
{
    std::lock_guard<std::mutex> locker(mutex_);
    if (!inited_) {
        return;
    }

    UrmaApi::urma_log_set_level(UrmaGetLogLevel());
}

namespace {
/* 懒初始化容量来源: 与 ArraySet<Socket> 对齐覆盖进程合法 fd 范围; 未初始化(UT)时退回硬上限 */
uint32_t GetPendingCloseCapacity()
{
    uint32_t cap = ArraySet<Socket>::GetInstance().Capacity();
    return (cap > 0) ? cap : FD_CAPACITY_HARD_LIMIT;
}
} // namespace

void UrmaBackend::EnsurePendingCloseRegistry() noexcept
{
    if (pending_close_slots_.load(std::memory_order_acquire) != nullptr) {
        return;
    }
    std::call_once(pending_close_once_, [this] {
        const uint32_t cap = GetPendingCloseCapacity();
        auto *slots = new (std::nothrow) PendingCloseSlot[cap]();
        if (slots == nullptr) {
            UBS_SLOG_ERR("Allocating the pending-close registry failed, so pending-close optimization is disabled and "
                         "close paths may be slower; check memory for capacity slots. ( capacity=" << cap << " )");
            return;
        }
        pending_close_capacity_.store(cap, std::memory_order_release);
        pending_close_slots_.store(slots, std::memory_order_release);
    });
}

void UrmaBackend::HoldPendingClose(int fd, Socket *sock) noexcept
{
    EnsurePendingCloseRegistry();
    auto *slots = pending_close_slots_.load(std::memory_order_acquire);
    if (UNLIKELY(slots == nullptr || fd < 0 ||
                 static_cast<uint32_t>(fd) >= pending_close_capacity_.load(std::memory_order_acquire))) {
        return;
    }

    /* 先取 hold 引用再发布槽位: 若先 exchange 后增引用, Release 可能抢在中间 drop 掉未持有的引用 */
    sock->IncreaseRef();
    Socket *old = slots[fd].sock.exchange(sock, std::memory_order_acq_rel);
    slots[fd].placeholder_taken.store(false, std::memory_order_release);
    if (UNLIKELY(old != nullptr)) {
        /* 覆盖陈旧条目 (占位机制保证正常不会发生; 与旧 map 覆盖语义一致) */
        old->DecreaseRef();
    }
}

void UrmaBackend::ReleasePendingClose(int fd) noexcept
{
    auto *slots = pending_close_slots_.load(std::memory_order_acquire);
    if (UNLIKELY(slots == nullptr || fd < 0 ||
                 static_cast<uint32_t>(fd) >= pending_close_capacity_.load(std::memory_order_acquire))) {
        return;
    }

    auto &slot = slots[fd];
    Socket *sock = slot.sock.exchange(nullptr, std::memory_order_acq_rel);
    if (sock == nullptr) {
        return;
    }
    const bool taken = slot.placeholder_taken.exchange(false, std::memory_order_acq_rel);
    if (taken) {
        /*
         * return the placeholder-held fd number to the kernel pool: 占位 fd 号在 close 前仍被
         * 内核占用, 不可能重分配给新连接, 先 exchange 指针再 close 是安全的。
         */
        (void)LibcApi::close(fd);
    }
    sock->DecreaseRef(); /* refcount 归零触发 ~UrmaSocket 安全析构 */
    UBS_VLOG_TRACE("pending-close hold released for fd(%d)", fd);
}

bool UrmaBackend::HasPendingClose(int fd) noexcept
{
    auto *slots = pending_close_slots_.load(std::memory_order_acquire);
    if (UNLIKELY(slots == nullptr || fd < 0 ||
                 static_cast<uint32_t>(fd) >= pending_close_capacity_.load(std::memory_order_acquire))) {
        return false;
    }
    return slots[fd].sock.load(std::memory_order_acquire) != nullptr;
}

void UrmaBackend::MarkFdRetired(int fd) noexcept
{
    auto *slots = pending_close_slots_.load(std::memory_order_acquire);
    if (UNLIKELY(slots == nullptr || fd < 0 ||
                 static_cast<uint32_t>(fd) >= pending_close_capacity_.load(std::memory_order_acquire))) {
        return;
    }
    slots[fd].retired.store(true, std::memory_order_release);
}

void UrmaBackend::ClearFdRetired(int fd) noexcept
{
    auto *slots = pending_close_slots_.load(std::memory_order_acquire);
    if (UNLIKELY(slots == nullptr || fd < 0 ||
                 static_cast<uint32_t>(fd) >= pending_close_capacity_.load(std::memory_order_acquire))) {
        return;
    }
    slots[fd].retired.store(false, std::memory_order_release);
}

bool UrmaBackend::IsFdRetired(int fd) noexcept
{
    auto *slots = pending_close_slots_.load(std::memory_order_acquire);
    if (UNLIKELY(slots == nullptr || fd < 0 ||
                 static_cast<uint32_t>(fd) >= pending_close_capacity_.load(std::memory_order_acquire))) {
        return false;
    }
    return slots[fd].retired.load(std::memory_order_acquire);
}

void UrmaBackend::ClearPendingClose() noexcept
{
    auto *slots = pending_close_slots_.load(std::memory_order_acquire);
    if (slots == nullptr) {
        return;
    }
    const uint32_t cap = pending_close_capacity_.load(std::memory_order_acquire);

    for (uint32_t i = 0; i < cap; ++i) {
        Socket *sock = slots[i].sock.exchange(nullptr, std::memory_order_acq_rel);
        if (sock == nullptr) {
            continue;
        }
        const bool taken = slots[i].placeholder_taken.exchange(false, std::memory_order_acq_rel);
        if (taken) {
            (void)LibcApi::close(static_cast<int>(i));
        }
        sock->DecreaseRef();
    }
}

bool UrmaBackend::TakeFdPlaceholder(int fd) noexcept
{
    auto *slots = pending_close_slots_.load(std::memory_order_acquire);
    if (UNLIKELY(slots == nullptr || fd < 0 ||
                 static_cast<uint32_t>(fd) >= pending_close_capacity_.load(std::memory_order_acquire))) {
        return false;
    }

    auto &slot = slots[fd];
    Socket *sock = slot.sock.load(std::memory_order_acquire);
    if (sock == nullptr) {
        /* send CQE already arrived and released the hold (race window): the WR is
         * done, the caller closing the fd itself */
        return false;
    }
    if (slot.placeholder_taken.load(std::memory_order_acquire)) {
        return true; /* 幂等: 仅 owner 线程写入该标志 */
    }

    if (!static_cast<UrmaSocket *>(sock)->FdDuplicated()) {
        if (!DropTcpRetainFd(fd)) {
            UBS_SLOG_WARN("Duping /dev/null onto the socket fd for pending-close placeholder failed, so the placeholder "
                          "is skipped and fd reuse races may worsen; check devnull_fd and dup permissions. ( fd="
                          << fd << ", devnull_fd=" << dev_null_fd_ << " )");
            return false;
        }
    }
    Socket *expected = sock;
    if (!slot.sock.compare_exchange_strong(expected, sock, std::memory_order_acquire, std::memory_order_relaxed)) {
        return false;
    }
    slot.placeholder_taken.store(true, std::memory_order_release);
    return true;
}

void UrmaBackend::RecordBrokenConn(uint64_t conn_addr_id, uint64_t conn_id) noexcept
{
    if (conn_addr_id == 0 || conn_id == 0) {
        return;
    }
    std::lock_guard<std::mutex> locker(broken_conn_mutex_);
    broken_conns_[conn_addr_id] = conn_id;
}

uint64_t UrmaBackend::TakeBrokenConnId(uint64_t conn_addr_id) noexcept
{
    std::lock_guard<std::mutex> locker(broken_conn_mutex_);
    auto iter = broken_conns_.find(conn_addr_id);
    if (iter == broken_conns_.end()) {
        return 0;
    }
    return iter->second;
}

void UrmaBackend::EraseBrokenConn(uint64_t conn_addr_id) noexcept
{
    std::lock_guard<std::mutex> locker(broken_conn_mutex_);
    broken_conns_.erase(conn_addr_id);
}

/* global monotonic connection id generator, shared by sync/async accept paths, 0 is reserved as invalid */
static std::atomic<uint64_t> g_conn_id{0};

uint64_t UrmaBackend::AllocConnId() noexcept
{
    return g_conn_id.fetch_add(1, std::memory_order_relaxed) + 1;
}

bool UrmaBackend::DropTcpRetainFd(int fd) noexcept
{
    if (UNLIKELY(dev_null_fd_ < 0)) {
        UBS_SLOG_WARN("DropTcpRetainFd skipped because /dev/null was never opened, so the kernel may retain the TCP fd "
                      "longer; ensure InitDevNullFd succeeded. ( fd=" << fd << " )");
        return false;
    }
    static constexpr int RETRY_INTERVAL_US = 100;
    static constexpr int RETRY_MAX_TIMES = 3;
    int retry_times = 0;
    while (true) {
        const int ret = LibcApi::dup3(dev_null_fd_, fd, O_CLOEXEC);
        if (ret == fd) {
            return true;
        }
        const int savedErrno = errno;
        if (savedErrno != EINTR && savedErrno != EBUSY) {
            UBS_SLOG_WARN("Duping /dev/null onto the socket fd failed, so the TCP retain fd could not be dropped; check "
                          "errno and whether the fd is still valid. ( fd=" << fd << ", errno=" << savedErrno
                          << ", err=" << strerror(savedErrno) << " )");
            return false;
        }
        if (++retry_times > RETRY_MAX_TIMES) {
            UBS_SLOG_WARN("Duping /dev/null onto the socket fd failed after retries, so the TCP retain fd could not be "
                          "dropped; investigate persistent EINTR/EBUSY or fd state. ( fd=" << fd
                          << ", retries=" << RETRY_MAX_TIMES << ", errno=" << savedErrno
                          << ", err=" << strerror(savedErrno) << " )");
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(RETRY_INTERVAL_US));
    }
    UBS_SLOG_WARN("Dropping the TCP retain fd failed unexpectedly, so the placeholder was not installed; check prior "
                  "dup warnings for this fd. ( fd=" << fd << " )");
    return false;
}

void UrmaBackend::LogInvalidFd(int fd, Socket *sock, const char *site) noexcept
{
    /* fd 仍映射到非 URMA socket：fd 被复用/降级覆盖，属于真实异常，保持 ERR。
     * fd 已移除且标记过 retired：正常关闭收尾的残留 CQE，降级为 DEBUG。
     * fd 已移除但未标记 retired：非正常移除（建链失败清理等），保持 ERR。 */
    if (sock == nullptr && IsFdRetired(fd)) {
        UBS_VLOG_DEBUG("socket is invalid for closed fd: %d (site=%s)", fd, site);
        return;
    }
    UBS_SLOG_ERR("A completion referenced an invalid or non-URMA socket fd, so the CQE was dropped; investigate fd "
                 "reuse, teardown races, or wrong protocol at this site. ( fd=" << fd << ", site=" << site << " )");
}

void UrmaBackend::TryBreakConnection(UrmaSocket &sock, const urma_cr_t &cr, bool cool_down_path, uint32_t seq_no)
{
    const int64_t seq_show = (seq_no == INVALID_CR_SEQ_NO) ? -1 : static_cast<int64_t>(seq_no);

    if (!sock.LinkSwitchEnable()) {
        UBS_SLOG_ERR("Link switching is disabled, so this URMA CR error did not break the connection; enable link "
                     "switching if path failover is expected. ( "
                     << sock.LogInfo() << ", status=" << static_cast<unsigned>(cr.status) << ", seq_no=" << seq_show
                     << ", user_ctx=" << cr.user_ctx << ", local_id=" << static_cast<unsigned>(cr.local_id)
                     << ", op_code=" << static_cast<unsigned>(cr.opcode)
                     << ", flag=0x" << std::hex << static_cast<unsigned>(cr.flag.value) << std::dec << " )");
        return;
    }
    if (sock.State() == SocketState::SOCK_STAT_BROKEN) {
        UBS_SLOG_DEBUG("skip breaking an already broken connection: "
                       << sock.LogInfo() << ", status=" << static_cast<unsigned>(cr.status) << ", seq_no=" << seq_show);
        return;
    }

    const bool is_client = sock.create_type_ == SOCK_CREATE_TYPE_CONNECT;
    if (cool_down_path && is_client) {
        urma_eid_t client_eid{};
        const urma_eid_t *client_eid_ptr = nullptr;
        auto context = sock.GetContext();
        if (context != nullptr) {
            client_eid = context->EidInfo().eid;
            client_eid_ptr = &client_eid;
        } else {
            UBS_SLOG_WARN("The connection will break without path cooling because the URMA context is null; check why "
                          "the context was cleared before this error path. ( "
                          << sock.LogInfo() << ", status=" << static_cast<unsigned>(cr.status)
                          << ", seq_no=" << seq_show << " )");
        }
        UrmaJettyPathPool::MarkPathCooling(sock.DstIp(), sock.PathId(), cr.status, client_eid_ptr);
    }

    if (is_client) {
        RecordBrokenConn(sock.GetPeerAddrId(), sock.GetConnId());
    }
    sock.State(SocketState::SOCK_STAT_BROKEN);
    if (!sock.FdDuplicated()) {
        LibcApi::shutdown(sock.Fd(), SHUT_RD);
    }
    sock.NotifySocketReadable();
    /* Break the TX-credit deadlock: a broken socket's in-flight PRE_WRITE charges will
     * never be ACKed. Release them now so the process-level TX pool refills and parked
     * writers on healthy sockets can resume. Idempotent with HandleErrorCqe's per-type
     * release above (which runs first for sender-side error CQEs) and with the eventual
     * UnInitialize. Gated by the TX limiter switch to avoid touching the singleton on the
     * common path where tx_fc is off. */
    if (sock.FcTxCredit().TxCreditEnabled()) {
        sock.FcTxCredit().ReleaseInFlightTxCredit();
    }
    UBS_SLOG_ERR("An URMA completion error broke this connection and left the socket BROKEN so later I/O returns "
                 "EPIPE; check peer/link health and whether path cooling or reconnect is expected. ( "
                 << sock.LogInfo() << ", status=" << static_cast<unsigned>(cr.status) << ", seq_no=" << seq_show
                 << ", user_ctx=" << cr.user_ctx << ", local_id=" << static_cast<unsigned>(cr.local_id)
                 << ", op_code=" << static_cast<unsigned>(cr.opcode)
                 << ", flag=0x" << std::hex << static_cast<unsigned>(cr.flag.value) << std::dec
                 << ", path_id=" << sock.PathId()
                 << ", path_cooling=" << static_cast<int>(cool_down_path && is_client) << " )");
}

void UrmaBackend::HandleErrorCqe(urma_cr_t *cr, const UrmaContextPtr &ctx)
{
    if (cr->status == URMA_CR_WR_SUSPEND_DONE || cr->status == URMA_CR_WR_FLUSH_ERR_DONE) {
        if (jetty_pool_ != nullptr) {
            jetty_pool_->DrainFlushedJetty(ctx, cr->local_id,
                                           [this](urma_cr_t *drain_cr, const UrmaContextPtr &drain_ctx) {
                                               HandleErrorCqe(drain_cr, drain_ctx);
                                           });
        }
        HousekeepingEvent evt;
        evt.ctx = ctx;
        evt.fd = 0;
        evt.jetty_id = cr->local_id;
        evt.cr_status = static_cast<int32_t>(cr->status);
        evt.cr_flag = cr->flag;
        UrmaJettyPoolHouseKeeper::Instance().SubmitEvent(std::move(evt));
        // Hardware constructs a fake CQE, and user_ctx is invalid.
        UBS_VLOG_DEBUG("handle error cr for flush/suspend done: status=%u, user_ctx=%lu, op_code=%u, flag=0x%hhx",
                       cr->status, cr->user_ctx, cr->opcode, cr->flag.value);
        return;
    }
    if (cr->flag.bs.s_r == 0 && cr->user_ctx != 0) {
        const SenderCRContext cr_context{cr->user_ctx};
        if (cr_context.type == TIME_PAGE_READ) {
            /* Failed peer-time READ: no staleness update, but the landing slot and the socket's
             * in-flight marker must be released on every exit path (invalid fd / gen mismatch). */
            auto &timePage = GetTimePage();
            const int timeFd = static_cast<int>(cr_context.fd);
            auto timeSock = ArraySet<Socket>::GetInstance().GetItem(timeFd);
            if (timeSock != nullptr && timeSock->Type() == SocketProtocol::URMA) {
                auto urmaSock = RefStaticCastToRaw<UrmaSocket>(timeSock);
                if (cr_context.gen == urmaSock->CqeGeneration()) {
                    urmaSock->FinishPeerTimeRead();
                }
            }
            timePage.FreeSlot(static_cast<uint32_t>(cr_context.seq_no));
        }
        if (cr_context.type == READ_DATA_REQUEST) {
            UrmaRxReadingInflight::Decrease();
        }
    }

    int sock_fd = -1;
    uint8_t cqe_gen = 0;
    uint32_t seq_no = INVALID_CR_SEQ_NO;
    if (cr->flag.bs.s_r != 0) {
        /* Receiver-side error: user_ctx is a ReceiverCRContext (recv page/JFR hint, no routing
         * info). The routing fd/gen always come from the immediate data stamped by the sender. */
        if (cr->opcode == URMA_CR_OPC_WRITE_WITH_IMM || cr->opcode == URMA_CR_OPC_SEND_WITH_IMM) {
            const WriteImmData imm{cr->imm_data};
            sock_fd = static_cast<int>(imm.ubsocket.fd);
            cqe_gen = static_cast<uint8_t>(imm.ubsocket.gen);
        }
    } else if (cr->user_ctx != 0) {
        SenderCRContext tmp_ctx{cr->user_ctx};
        sock_fd = static_cast<int>(tmp_ctx.fd);
        cqe_gen = tmp_ctx.gen;
        seq_no = static_cast<uint32_t>(tmp_ctx.seq_no);
    }

    if (sock_fd < 0) {
        UBS_SLOG_WARN("An error completion had no routable socket fd, so connection break/notify was skipped; inspect "
                      "imm_data/user_ctx encoding for corrupt CQEs. ( status=" << static_cast<unsigned>(cr->status)
                      << ", user_ctx=" << cr->user_ctx << ", op_code=" << static_cast<unsigned>(cr->opcode)
                      << ", flag=0x" << std::hex << static_cast<unsigned>(cr->flag.value) << std::dec << " )");
        return;
    }

    auto sock = ArraySet<Socket>::GetInstance().GetItem(sock_fd);
    if (UNLIKELY(sock == nullptr || sock->Type() != SocketProtocol::URMA)) {
        /* pending-close hold */
        if (sock == nullptr) {
            ReleasePendingClose(sock_fd);
        }
        UBS_VLOG_TRACE(
            "handle error cr failed for fd invalid: status=%u, user_ctx=%lu, op_code=%u, flag=0x%hhx, fd: %d",
            cr->status, cr->user_ctx, cr->opcode, cr->flag.value, sock_fd);
        return;
    }

    auto urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
    if (UNLIKELY(cqe_gen != urma_sock->CqeGeneration())) {
        /* 上一连接的晚到错误 CQE 属预期内 (fd 复用/teardown flush): 不污染新 socket 状态,
         * TRACE 级避免风暴刷屏 */
        UBS_VLOG_TRACE("drop stale error cqe for fd(%d) gen mismatch: ctx_gen=%u cur_gen=%u status=%u", sock_fd,
                       static_cast<unsigned>(cqe_gen), static_cast<unsigned>(urma_sock->CqeGeneration()),
                       static_cast<unsigned>(cr->status));
        return;
    }

    if (cr->flag.bs.s_r == 0) {
        SenderCRContext cr_context{cr->user_ctx};
        if (cr_context.type == KEEP_ALIVE_PROBE) {
            // no need switch route for keep_alive probe
            UBS_SLOG_WARN("A keepalive probe CR failed and was ignored without breaking the connection; check "
                          "peer/link health if probes keep failing. ( "
                          << urma_sock->LogInfo() << ", status=" << static_cast<unsigned>(cr->status)
                          << ", user_ctx=" << cr->user_ctx << ", op_code=" << static_cast<unsigned>(cr->opcode)
                          << ", flag=0x" << std::hex << static_cast<unsigned>(cr->flag.value) << std::dec << " )");
            return;
        }
        if (cr_context.type == READ_DATA_REQUEST) {
            /*
            * A failed READ batch never produces DataReadFinished: tear the chain down here
            * and return its batch credits, otherwise process-level READ credits leak forever
            * and starve every large-message connection in the end.
            */
            auto *rx_ops = urma_sock->GetUrmaRxOps();
            if (rx_ops != nullptr) {
                rx_ops->FcAbortRead(cr_context.seq_no);
            }
        } else if (cr_context.type == CTRL_DATA_INLINE) {
            /* A failed shared small-IO SEND will not produce a success CQE; return its conn-buf page now. */
            urma_sock->ReleaseInlineSendBuf(static_cast<uint32_t>(cr_context.seq_no));
        } else if (cr_context.type == CTRL_DATA_REQUEST) {
            /* PRE_WRITE / PRE_WRITE_COMPOSE sender CQE flushed: the ACK will never arrive, so
             * return this socket's in-flight TX byte charge now. Without this the killed-peer
             * deadlock pins the process-level pool until UnInitialize (which never runs while
             * every writer is parked). Bulk-release is idempotent; the subsequent
             * TryBreakConnection below re-confirms and tops up any residual. */
            urma_sock->FcTxCredit().ReleaseInFlightTxCredit();
        }
    }

    if (cr->flag.bs.s_r != 0 && (cr->opcode == URMA_CR_OPC_WRITE_WITH_IMM || cr->opcode == URMA_CR_OPC_SEND_WITH_IMM)) {
        /* 无 jetty (fd 复用尚未建链 / 资源已并发销毁) 时跳过 recv WR 回填, 后续错误状态处理照常 */
        if (LIKELY(urma_sock->JettyReady())) {
            if (urma_sock->GetConnBufMode() == ConnBufMode::SHARED_CONN_BUF &&
                urma_sock->ConnBufRxHandler() != nullptr) {
                urma_sock->ConnBufRxHandler()->RefillRecvWr(sock, ReceiverCRContext{cr->user_ctx});
            } else if (urma_sock->GetConnBufMode() != ConnBufMode::SHARED_CONN_BUF) {
                urma_sock->PostEmptyRecvWorkerRecords();
            }
        } else {
            UBS_SLOG_WARN("Dropped a stale read-done CQE because the jetty is not ready, so no further completion "
                          "handling runs for it; ignore if this follows fd reuse or teardown. ( "
                          << urma_sock->LogInfo() << ", seq_no="
                          << (seq_no == INVALID_CR_SEQ_NO ? static_cast<int64_t>(-1) : static_cast<int64_t>(seq_no))
                          << " )");
        }
    }
    HousekeepingEvent evt;
    evt.ctx = ctx;
    evt.fd = static_cast<uint32_t>(sock_fd);
    evt.jetty_id = cr->local_id;
    evt.cr_status = static_cast<int32_t>(cr->status);
    evt.cr_flag = cr->flag;
    UrmaJettyPoolHouseKeeper::Instance().SubmitEvent(std::move(evt));
    switch (cr->status) {
        case URMA_CR_SUCCESS:
            break;
        // switch route with client path cooling status 2/4/9/10
        case URMA_CR_LOC_LEN_ERR:
        case URMA_CR_LOC_ACCESS_ERR:
        case URMA_CR_ACK_TIMEOUT_ERR:
        case URMA_CR_RNR_RETRY_CNT_EXC_ERR:
            TryBreakConnection(*urma_sock, *cr, true, seq_no);
            break;
        // broken channel without path cooling status 1/3/5/6/7/8/11/14/15/16
        case URMA_CR_UNSUPPORTED_OPCODE_ERR:
        case URMA_CR_LOC_OPERATION_ERR:
        case URMA_CR_REM_RESP_LEN_ERR:
        case URMA_CR_REM_UNSUPPORTED_REQ_ERR:
        case URMA_CR_REM_OPERATION_ERR:
        case URMA_CR_REM_ACCESS_ABORT_ERR:
        case URMA_CR_WR_FLUSH_ERR:
        case URMA_CR_WR_UNHANDLED:
        case URMA_CR_LOC_DATA_POISON:
        case URMA_CR_REM_DATA_POISON:
            TryBreakConnection(*urma_sock, *cr, false, seq_no);
            break;
        // Flush/suspend done CQEs are handled before looking up the socket.
        default:
            UBS_SLOG_WARN("Skipped breaking the connection for an unrecognized CQE status, so the socket stays up; "
                          "check whether this status needs a break policy. ( "
                          << urma_sock->LogInfo() << ", status=" << static_cast<unsigned>(cr->status)
                          << ", user_ctx=" << cr->user_ctx << ", local_id=" << static_cast<unsigned>(cr->local_id)
                          << ", op_code=" << static_cast<unsigned>(cr->opcode)
                          << ", flag=0x" << std::hex << static_cast<unsigned>(cr->flag.value) << std::dec << " )");
            break;
    }
}

Result UrmaBackend::HandleCqe(uint32_t flags, int cr_count, urma_cr_t *cr, const UrmaContextPtr &ctx)
{
    (void)flags;

    constexpr uint32_t SOCKET_CACHE_SLOTS = 4;
    constexpr uint32_t SOCKET_CACHE_MASK = SOCKET_CACHE_SLOTS - 1U;
    int cached_fds[SOCKET_CACHE_SLOTS] = {-1, -1, -1, -1};
    SocketPtr cached_socks[SOCKET_CACHE_SLOTS];
    auto lookup_socket = [&](int fd) -> const SocketPtr & {
        const uint32_t slot = static_cast<uint32_t>(fd) & SOCKET_CACHE_MASK;
        if (cached_fds[slot] != fd || cached_socks[slot] == nullptr) {
            cached_socks[slot] = ArraySet<Socket>::GetInstance().GetItem(fd);
            cached_fds[slot] = (cached_socks[slot] != nullptr) ? fd : -1;
        }
        return cached_socks[slot];
    };
    auto invalidate_cache = [&](int fd) {
        const uint32_t slot = static_cast<uint32_t>(fd) & SOCKET_CACHE_MASK;
        if (cached_fds[slot] == fd) {
            cached_fds[slot] = -1;
            cached_socks[slot] = nullptr;
        }
    };
    auto clear_cache = [&]() {
        for (uint32_t s = 0; s < SOCKET_CACHE_SLOTS; ++s) {
            cached_fds[s] = -1;
            cached_socks[s] = nullptr;
        }
    };

    constexpr uint32_t MAX_BATCH_NOTIFY_SOCKS = 32;
    SocketPtr notify_socks[MAX_BATCH_NOTIFY_SOCKS];
    uint32_t notify_cnt = 0;
    auto flush_readable_notifies = [&]() {
        for (uint32_t n = 0; n < notify_cnt; ++n) {
            RefStaticCastToRaw<UrmaSocket>(notify_socks[n])->NotifySocketReadable();
            notify_socks[n] = nullptr;
        }
        notify_cnt = 0;
    };
    auto record_readable = [&](const SocketPtr &sock) {
        if (notify_cnt > 0 && notify_socks[notify_cnt - 1].Get() == sock.Get()) {
            return;
        }
        for (uint32_t n = 0; n < notify_cnt; ++n) {
            if (notify_socks[n].Get() == sock.Get()) {
                return;
            }
        }
        if (UNLIKELY(notify_cnt >= MAX_BATCH_NOTIFY_SOCKS)) {
            flush_readable_notifies();
        }
        notify_socks[notify_cnt++] = sock;
    };

    for (auto i = 0; i < cr_count; i++) {
        if (cr[i].status != URMA_CR_SUCCESS) {
            HandleErrorCqe(&cr[i], ctx);
            clear_cache();
            continue;
        }

        if (cr[i].flag.bs.s_r == 0) { // sender side
            if (cr[i].user_ctx != 0) {
                SenderCRContext cr_context{cr[i].user_ctx};
                if (cr_context.type == CLOSE_NOTIFY) {
                    /* pending-close hold: the CLOSE WR has been flushed to the peer —
                     * the held socket (fd already left ArraySet) can now be released */
                    invalidate_cache(static_cast<int>(cr_context.fd));
                    ReleasePendingClose(cr_context.fd);
                    continue;
                }
                if (cr_context.type == CTRL_DATA_INLINE) {
                    const int sock_fd = static_cast<int>(cr_context.fd);
                    const auto buf_id = static_cast<uint32_t>(cr_context.seq_no);
                    const auto &sock = lookup_socket(sock_fd);
                    if (UNLIKELY(sock == nullptr || sock->Type() != SocketProtocol::URMA)) {
                        LogInvalidFd(sock_fd, sock.Get(), "inline_send_done");
                        continue;
                    }
                    auto urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
                    if (UNLIKELY(!urma_sock->JettyReady())) {
                        UBS_VLOG_WARN("drop stale inline send cqe for fd(%d) without jetty: buf_id=%u", sock_fd,
                                      buf_id);
                        continue;
                    }
                    if (UNLIKELY(cr_context.gen != urma_sock->CqeGeneration())) {
                        UBS_VLOG_WARN("drop inline send cqe for fd(%d) gen mismatch: ctx_gen=%u cur_gen=%u buf_id=%u",
                                      sock_fd, static_cast<unsigned>(cr_context.gen),
                                      static_cast<unsigned>(urma_sock->CqeGeneration()), buf_id);
                        continue;
                    }
                    urma_sock->HandleInlineSendCompletion(buf_id);
                    continue;
                }
                /* SHUTDOWN_NOTIFY/KEEP_ALIVE_PROBE 走零 payload SEND_IMM, 发送 CQE 无资源
                 * 释放、无状态推进, 与其他无需本地完成处理的 type 一并在此兜底丢弃。 */
                if (cr_context.type == TIME_PAGE_READ) {
                    const int sock_fd = static_cast<int>(cr_context.fd);
                    const uint32_t slot = static_cast<uint32_t>(cr_context.seq_no);
                    auto &timePage = GetTimePage();
                    const auto &sock = lookup_socket(sock_fd);
                    if (sock != nullptr && sock->Type() == SocketProtocol::URMA) {
                        auto urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
                        /* Only the connection that posted the READ may clear its in-flight flag;
                         * a late CQE from a reused fd must not disturb the new socket. */
                        if (cr_context.gen == urma_sock->CqeGeneration()) {
                            if (urma_sock->JettyReady() && slot >= UrmaTimePage::kFirstDataSlot &&
                                slot < UrmaTimePage::kSlotCount) {
                                /* The READ completion already ordered the peer DMA write before this CQE,
                                 * and this slot has no local writer, so a plain load is sufficient. */
                                const uint64_t peerTime = *reinterpret_cast<const uint64_t *>(timePage.SlotAddr(slot));
                                urma_sock->ComputePeerTimeStaleness(peerTime);
                                /* TODO: use the returned staleness (ns) with a timeout threshold to detect
                                 * that the peer process has stopped refreshing its published time. */
                            }
                            urma_sock->FinishPeerTimeRead();
                        }
                    }
                    timePage.FreeSlot(slot);
                    continue;
                }
                if (cr_context.type != READ_DATA_REQUEST) {
                    continue;
                }
                UrmaRxReadingInflight::Decrease();
                auto sock_fd = cr_context.fd;
                auto seq_no = cr_context.seq_no;
                UBS_VLOG_TRACE("send side cqe user ctx(0x%lx) socket(%d) seq_no(%u)", cr[i].user_ctx, sock_fd, seq_no);
                const auto &sock = lookup_socket(static_cast<int>(sock_fd));
                if (UNLIKELY(sock == nullptr || sock->Type() != SocketProtocol::URMA)) {
                    LogInvalidFd(sock_fd, sock.Get(), "read_done");
                    continue;
                }
                auto urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
                if (UNLIKELY(!urma_sock->JettyReady())) {
                    /* fd 复用后新 socket 尚在协商 / 资源已并发销毁: 丢弃上一连接的晚到 READ 完成 CQE */
                    UBS_SLOG_WARN("Dropped a stale read-done CQE because the jetty is not ready, so the sequence was "
                                  "not completed; ignore if this follows fd reuse or teardown. ( "
                                  << urma_sock->LogInfo() << ", seq_no=" << seq_no << " )");
                    continue;
                }
                if (UNLIKELY(cr_context.gen != urma_sock->CqeGeneration())) {
                    /* fd 复用后世代不同: 丢弃上一连接的晚到 READ 完成 CQE */
                    UBS_SLOG_WARN("Dropped a read-done CQE due to generation mismatch after fd reuse, so it will not "
                                  "update the new socket; ignore unless mismatches spike. ( "
                                  << urma_sock->LogInfo() << ", ctx_gen=" << static_cast<unsigned>(cr_context.gen)
                                  << ", cur_gen=" << static_cast<unsigned>(urma_sock->CqeGeneration())
                                  << ", seq_no=" << seq_no << " )");
                    continue;
                }
                urma_sock->DataReadFinished(seq_no);
                continue;
            }
            continue;
        }

        // receiver side
        if (cr[i].opcode == URMA_CR_OPC_WRITE_WITH_IMM || cr[i].opcode == URMA_CR_OPC_SEND_WITH_IMM) {
            /* receiver-side CQE: user_ctx is a ReceiverCRContext (recv buffer hint, not routing);
             * the routing fd/gen always come from the imm data stamped by the sender.
             * fd 0 is a valid descriptor, so only negative values are rejected. */
            const ReceiverCRContext recv_ctx{cr[i].user_ctx};
            const WriteImmData imm{cr[i].imm_data};
            const int fd = static_cast<int>(imm.ubsocket.fd);
            if (UNLIKELY(fd < 0)) {
                UBS_SLOG_WARN("A recv-imm CQE carried a negative fd in immediate data, so routing was skipped; "
                              "check peer encoding of WriteImmData/fd injection. ( imm=0x" << std::hex
                              << cr[i].imm_data << std::dec << " )");
                RefillPoolRecvWr(recv_ctx);
                continue;
            }
            const auto &sock = lookup_socket(fd);
            if (UNLIKELY(sock == nullptr || sock->Type() != SocketProtocol::URMA)) {
                LogInvalidFd(fd, sock.Get(), "recv_imm");
                RefillPoolRecvWr(recv_ctx);
                continue;
            }

            auto urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
            auto *rx_path = urma_sock->ConnBufRxHandler();
            const bool shared = urma_sock->GetConnBufMode() == ConnBufMode::SHARED_CONN_BUF;
            if (UNLIKELY(!urma_sock->JettyReady())) {
                if (shared && rx_path != nullptr) {
                    rx_path->RefillRecvWr(sock, recv_ctx);
                } else {
                    UBS_SLOG_WARN("Dropped a stale recv-imm CQE because the jetty is not ready, so no recv WR refill or "
                                  "readable notify runs for it; ignore if this follows fd reuse or teardown. ( "
                                  << urma_sock->LogInfo() << " )");
                }
                continue;
            }
            const uint8_t gen = static_cast<uint8_t>(imm.ubsocket.gen);
            if (UNLIKELY(gen != urma_sock->CqeGeneration())) {
                if (shared && rx_path != nullptr) {
                    rx_path->RefillRecvWr(sock, recv_ctx);
                } else {
                    UBS_SLOG_WARN("Dropped a recv-imm CQE due to generation mismatch after fd reuse, so it will not "
                                  "touch the new socket; ignore unless mismatches spike. ( "
                                  << urma_sock->LogInfo() << ", ctx_gen=" << static_cast<unsigned>(gen)
                                  << ", cur_gen=" << static_cast<unsigned>(urma_sock->CqeGeneration()) << " )");
                }
                continue;
            }

            auto *rx_ops = urma_sock->GetUrmaRxOps();
            if (shared) {
                if (UNLIKELY(rx_ops == nullptr || rx_path == nullptr)) {
                    UBS_VLOG_WARN("drop shared recv-imm cqe for fd(%d) without bound rx path", fd);
                    continue;
                }
                Result res = UBS_ERROR;
                if (recv_ctx.with_buf.use_buf != 0) {
                    res = rx_path->OnDataCqe(*rx_ops, sock, imm, recv_ctx, 0);
                    if (LIKELY(res == UBS_OK)) {
                        record_readable(sock);
                    } else if (UNLIKELY(res != UBS_LATER_SEQ && res != UBS_DEFERRED)) {
                        UBS_VLOG_ERR("socket fd(%d) process shared data cqe failed: %d", fd, res);
                    }
                } else {
                    res = rx_path->OnControlCqe(sock, imm, recv_ctx);
                    if (UNLIKELY(res != UBS_OK)) {
                        UBS_VLOG_ERR("socket fd(%d) process shared control cqe failed: %d", fd, res);
                    }
                }
            } else if (LIKELY(rx_ops != nullptr && rx_path != nullptr)) {
                /* Dedicate conn-buf keeps the legacy full dispatch: refill the ring WR
                 * then route by imm opcode (data / ACK / close notification). */
                (void)rx_path->OnControlCqe(sock, imm, recv_ctx);
            } else {
                /* Unbound socket (UT / early teardown): keep the legacy direct dispatch. */
                urma_sock->PostEmptyRecvWorkerRecords();
                urma_sock->HandleRecvCqe(imm);
            }
            if (alive_manager_->KeepAliveEnable()) {
                // receive and update active time
                urma_sock->GetAliveInfo()->UpdateActiveTime();
            }
        } else {
            // TODO: other opcode
        }
    }
    flush_readable_notifies();
    /* This thread just processed CQEs: opportunistically drain the parked READ chains
     * owned by this thread (the POLLER-mode batch-tail driver). */
    UrmaFcRxCreditLimiter::Instance().DrainOwnThread();
    return UBS_OK;
}

Result UrmaBackend::CreateSocket(int fd, SocketProtocol t, SocketPtr &outSocket) noexcept
{
    return UBS_OK;
}

Result UrmaBackend::CreateTxOps(SocketProtocol value, const SocketPtr &sock, DataTxOps *&ops) noexcept
{
    auto tx_ops = new (std::nothrow) UrmaTxOps(sock->raw_socket_);
    if (UNLIKELY(tx_ops == nullptr)) {
        UBS_SLOG_ERR("Creating URMA transmit ops failed, probably due to out-of-memory, so the socket cannot send over "
                     "URMA; retry after relieving memory pressure.");
        return UBS_MALLOC_FAILED;
    }

    ops = tx_ops;
    return UBS_OK;
}

Result UrmaBackend::CreateRxOps(SocketProtocol value, const SocketPtr &sock, DataRxOps *&ops) noexcept
{
    auto *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
    /* The receive slot storage is built here, where the socket is at hand for the failure report;
     * the connection takes it over. */
    SlotQueue *slots = SlotQueue::Create();
    UrmaRxOps *rx_ops = nullptr;
    if (slots != nullptr) {
        const int initErr = slots->Init();
        if (UNLIKELY(initErr != 0)) {
            UBS_SLOG_ERR("Rx slot array allocation failed so this connection cannot receive data; check memory "
                         "pressure and the in-flight window setting. ( "
                         << "errno=" << initErr << ", " << sock->LogInfo() << " )");
        }
        rx_ops = new (std::nothrow) UrmaRxOps(sock->raw_socket_, urma_sock->SockGeneration(), slots);
    }
    if (UNLIKELY(rx_ops == nullptr)) {
        /* The connection did not take the storage over, so it is released here. */
        delete slots;
        UBS_SLOG_ERR("Creating URMA receive ops failed, probably due to out-of-memory, so the socket cannot receive over "
                     "URMA; retry after relieving memory pressure.");
        return UBS_MALLOC_FAILED;
    }

    ops = rx_ops;
    return UBS_OK;
}

Result UrmaBackend::CreateAcceptorOps(SocketProtocol value, const SocketPtr &sock, AcceptorOps *&ops) noexcept
{
    (void)value;
    auto tmp_ops = new (std::nothrow) UrmaAcceptorOps(sock->raw_socket_);
    if (UNLIKELY(tmp_ops == nullptr)) {
        UBS_SLOG_ERR("Creating URMA acceptor ops failed, probably due to out-of-memory, so accept cannot proceed over "
                     "URMA; retry after relieving memory pressure.");
        return UBS_MALLOC_FAILED;
    }

    ops = tmp_ops;
    return UBS_OK;
}

Result UrmaBackend::CreateConnectorOps(SocketProtocol value, const SocketPtr &sock, ConnectorOps *&ops) noexcept
{
    auto tmp_ops = new (std::nothrow) UrmaConnectorOps(sock->raw_socket_);
    if (UNLIKELY(tmp_ops == nullptr)) {
        UBS_SLOG_ERR("Creating URMA connector ops failed, probably due to out-of-memory, so connect cannot proceed over "
                     "URMA; retry after relieving memory pressure.");
        return UBS_MALLOC_FAILED;
    }

    ops = tmp_ops;
    return UBS_OK;
}

bool UrmaBackend::GetPoolStats(UrmaPoolStats &stats) noexcept
{
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock() || !inited_ || io_buff_pool_ == nullptr) {
        return false;
    }
    stats = io_buff_pool_->GetPoolStats();
    return true;
}

bool UrmaBackend::GetJettyPoolStat(std::vector<UrmaJettyPoolCtxInfo> &ctxs,
                                   std::vector<UrmaJettyPoolStatRow> &rows) noexcept
{
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock() || !inited_ || jetty_pool_ == nullptr) {
        return false;
    }
    return jetty_pool_->CollectPoolStat(ctxs, rows);
}

int UrmaBackend::CollectIobufDump(shrink_allocator::FixedPoolDumpData &dump) noexcept
{
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        return EBUSY;
    }
    if (!inited_ || io_buff_pool_ == nullptr) {
        return ENODEV;
    }
    return io_buff_pool_->CollectIobufDump(dump);
}

IntermediateBufPool *UrmaBackend::GetConnBufPool() noexcept
{
    return conn_buf_pool_.Get();
}

UrmaIoBufferPool *UrmaBackend::GetAllocator() noexcept
{
    if (UNLIKELY(io_buff_pool_ == nullptr)) {
        io_buff_pool_ = MakeRef<UrmaIoBufferPool>();
    }
    return io_buff_pool_.Get();
}

Result UrmaBackend::InitObjectPool() noexcept
{
    auto result = UrmaDataMetaPool::Instance().Init();
    if (UNLIKELY(result != UBS_OK)) {
        return result;
    }
    return UrmaDataSlotPool::Instance().Init();
}

void UrmaBackend::UnInitObjectPool() noexcept
{
    UrmaDataSlotPool::Instance().UnInit();
    UrmaDataMetaPool::Instance().UnInit();
}

UrmaContextPoolPtr UrmaBackend::GetContextPoll() noexcept
{
    return context_pool_;
}

UrmaAggPollerSetPtr UrmaBackend::GetPollerSet() noexcept
{
    return poller_set_;
}

UrmaAbstractJettyPoolPtr UrmaBackend::GetJettyPool() noexcept
{
    return jetty_pool_;
}

UrmaAliveManagerPtr UrmaBackend::GetAliveManager() noexcept
{
    return alive_manager_;
}
} // namespace urma
} // namespace ubs
} // namespace ock
