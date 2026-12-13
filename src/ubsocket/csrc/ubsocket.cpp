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
#include <iostream>
#include <condition_variable>
#include <mutex>

#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_fd_table.h"
#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_signal_handler.h"
#include "common/ubsocket_thread_pool.h"
#include "common/ubsocket_version.h"
#include "core/ubsocket_conn_reactor.h"
#include "core/ubsocket_event_epoll.h"
#include "core/ubsocket_tx_cqe_poller.h"
/* ubsocket backend selection: urma only (see CMakeLists.txt) */
#ifdef URMA_BACKEND_ENABLED
#include "core/urma/urma_backend.h"
#define UBS_BACKEND_INIT()            urma::UrmaBackend::Instance().Init()
#define UBS_BACKEND_UNINIT()          urma::UrmaBackend::Instance().UnInit()
#define UBS_BACKEND_STOP_TX_ACK_TIMER() urma::UrmaBackend::Instance().StopTxAckTimer()
#define UBS_BACKEND_SET_LOG_LEVEL(l)  urma::UrmaBackend::Instance().SetLogLevel(l)
#define UBS_BACKEND_GET_ALLOCATOR()   urma::UrmaBackend::Instance().GetAllocator()
#define UBS_BACKEND_GET_CONN_BUF_POOL() urma::UrmaBackend::Instance().GetConnBufPool()
#define UBS_LOAD_FLAGS                (LOAD_LIBC | LOAD_URMA)
#else
#error "No backend enabled. Enable BUILD_URMA_DLOPEN_BACKEND or BUILD_URMA_LINK_BACKEND"
#endif
#include "include/ubsocket.h"
#include "profiling/statistics/cli_server.h"
#include "profiling/statistics/stat_export_worker.h"
#include "profiling/trace/ubsocket_trace.h"
#include "ubsocket_struct_helper.h"
#include "under_api/dl_api.h"

using namespace ock::ubs;

/* zero-intrusion auto init: with LD_PRELOAD, the library initializes itself lazily on the first intercepted
 * POSIX call, so the upper layer (brpc/gRPC/…) needs no explicit ubsocket_init call. There is deliberately no
 * auto uninit — a __attribute__((destructor)) runs too late at process exit (after other DSOs/TUs have run their
 * static destructors and while background worker threads are still live), so tearing down there would touch
 * already-destroyed singletons and crash; the OS reclaims all resources at exit anyway. The full init only runs
 * when UBS_ALLOWED_PROTOCOL is explicitly set (and resolves to a real protocol); otherwise the library stays
 * inert and every hijacked POSIX call passes through to libc (native TCP), keeping zero overhead. */
/* atomic: armed by the constructor's lightweight env probe when a URMA protocol is requested. Read by every
 * intercepted entry point as a cheap "should I take the URMA path?" gate before doing any heavier work. */
static std::atomic<bool> g_auto_init_pending{false};
/* atomic: set true once the heavyweight ubsocket_init has returned (success or not). Serves as the fast path so
 * post-init intercepted calls skip the mutex entirely. */
static std::atomic<bool> g_auto_init_done{false};
/* guards the init state machine below; a condition_variable lets non-initiator threads block instead of racing. */
static std::mutex g_auto_init_mutex;
static std::condition_variable g_auto_init_cv;
static bool g_auto_init_started = false;

/* Re-entrancy guard, scoped to the thread that actually runs ubsocket_init. ubsocket_init dlopen's liburma and
 * may synchronously re-enter intercepted POSIX entry points on the same thread (liburma's own socket/epoll calls).
 * Those re-entries must fall through to native passthrough rather than block on the init mutex, otherwise the init
 * thread deadlocks against itself. thread_local is the right tool because the re-entrancy is same-thread, not from
 * worker threads (internal workers already use LibcApi:: / eventfd / poll, which bypass the hijack). */
static thread_local bool g_auto_init_in_progress = false;

/* Deferred auto-init: the constructor below only probes UBS_ALLOWED_PROTOCOL to arm the gate; the real
 * ubsocket_init (which does the full settings load) runs lazily on the first intercepted POSIX call. Running the
 * full init in the constructor (before main) triggers a C++ static-initialization-order fiasco — namespace-scope
 * std::map/std::vector globals in liburma and other TUs are still zero-initialized, so the full URMA init reads
 * garbage and throws std::bad_array_new_length. */
void UbsocketEnsureAutoInit() noexcept
{
    if (g_auto_init_in_progress) {
        return; /* re-entrant call from the init thread → native passthrough */
    }
    if (g_auto_init_done.load(std::memory_order_acquire)) {
        return;
    }
    if (!g_auto_init_pending.load(std::memory_order_acquire)) {
        return; /* URMA not requested → native passthrough */
    }

    std::unique_lock<std::mutex> lock(g_auto_init_mutex);
    if (g_auto_init_done.load(std::memory_order_acquire)) {
        return;
    }
    if (!g_auto_init_started) {
        g_auto_init_started = true;
        g_auto_init_in_progress = true;
        lock.unlock();

        u_init_options_t options = {};
        options.allowed_protocol = 0; /* 0 → keep the env-derived value set by LoadEnv() inside ubsocket_init */
        (void)ubsocket_init(&options);

        g_auto_init_done.store(true, std::memory_order_release);
        g_auto_init_in_progress = false;
        g_auto_init_cv.notify_all();
        return;
    }

    /* Another thread is running the heavyweight init. Block until it finishes so this thread's intercepted call
     * observes UBS_INITED == true and takes the URMA path — otherwise it would fall through to native (UBS_INITED
     * is still false) and create a native socket, producing a native-vs-URMA handshake mismatch. */
    g_auto_init_cv.wait(lock, []() { return g_auto_init_done.load(std::memory_order_acquire); });
}

/* The constructor only probes UBS_ALLOWED_PROTOCOL with a lightweight getenv (not the full LoadEnv) to arm the
 * gate above. The full settings load stays in ubsocket_init() at init time, so env vars the caller sets
 * programmatically before explicit ubsocket_init() are honored. */
__attribute__((constructor)) static void UbsocketAutoInit()
{
    if (GlobalSetting::UrmaProtocolRequestedByEnv()) {
        g_auto_init_pending.store(true, std::memory_order_release);
    }
}

UBS_API int ubsocket_init_options(u_init_options_t *options)
{
    if (options == nullptr) {
        errno = EINVAL;
        return -1;
    }

    UBS_SLOG_DEBUG(*options);

    options->allowed_protocol = UBS_PROTOCOL_TCP; /* use raw tcp by default */
    options->lock_ops = nullptr;
    options->rw_lock_ops = nullptr;
    options->sem_ops = nullptr;
    options->rpc_id_ops = nullptr;

    return UBS_OK;
}

UBS_API int ubsocket_init(u_init_options_t *options)
{
    if (options == nullptr) {
        errno = EINVAL;
        return -1;
    }

    /* do this under mutex */
    std::lock_guard<std::mutex> guard(GlobalSetting::MUTEX);
    if (GlobalSetting::UBS_INITED) {
        return UBS_OK;
    }

    UBS_VLOG_DEBUG("init global setting");
    /* Full settings load happens here, at init time (not at library load): the constructor only probes
     * UBS_ALLOWED_PROTOCOL via getenv to arm the auto-init gate, so this is the single place env is fully read.
     * That lets the explicit-init path honor env vars the caller set programmatically (setenv/putenv) before
     * calling ubsocket_init(). */
    GlobalSetting::AddRules();
    GlobalSetting::LoadEnv();

    /* env UBS_ALLOWED_PROTOCOL decides the underlay protocol for zero-intrusion auto-init; an
     * explicit options->allowed_protocol (non-zero, from ubsocket_init) still overrides env. */
    if (options->allowed_protocol != 0) {
        GlobalSetting::UBS_ALLOWED_PROTOCOL = options->allowed_protocol;
    }
    // Conn mode is configured only through GlobalSetting::UBS_CONNECTS_MODE
    // (env/gflag: sync / half_async / full_async); no per-option overrides.

    auto result = GlobalSetting::VerifySetting();
    if (result != UBS_OK) {
        UBS_VLOG_ERR("initialize failed as options are invalid");
        errno = EINVAL;
        return -1;
    }

    /* 初始化 eventfd 分配策略并预扩容 fd 表：必须排在下面所有会打开 fd、会起线程的步骤之前。
     * 进程此刻若还是单线程，扩容是微秒级；
     * 即便已是多线程也只等一次 RCU 宽限期，后面 urma 初始化和建链期间不再扩容。失败只告警，不影响初始化。 */
    (void)InitFdTable(GlobalSetting::UBS_PRE_ALLOC_SYSTEM_FD_NUM);

    /* step2: load under api */
    UBS_VLOG_DEBUG("load under api");
    result = DlApi::Load(UBS_LOAD_FLAGS);
    if (result != UBS_OK) {
        errno = EBADF;
        return -1;
    }

    /* step3: register lock */
    UBS_VLOG_DEBUG("register mutex and sem ops");
    (void)LockRegistry::RegisterDefaultOps();

    if (options->lock_ops != nullptr) {
        result = LockRegistry::RegisterLockOps(options->lock_ops);
        if (result != UBS_OK) {
            errno = EBADF;
            return -1;
        }
    }

    if (options->rw_lock_ops != nullptr) {
        result = LockRegistry::RegisterRwLockOps(options->rw_lock_ops);
        if (result != UBS_OK) {
            errno = EBADF;
            return -1;
        }
    }

    if (options->sem_ops != nullptr) {
        result = LockRegistry::RegisterSemOps(options->sem_ops);
        if (result != UBS_OK) {
            errno = EBADF;
            return -1;
        }
    }

    if (options->rpc_id_ops != nullptr) {
        result = TraceRegistry::RegisterRpcIdOps(options->rpc_id_ops);
        if (result != UBS_OK) {
            errno = EBADF;
            return -1;
        }
    }

    /* step3: socket related initialization */
    ArraySet<Socket>::GetInstance().Init();
    g_socket_epoll_lock = LockRegistry::RW_LOCK_OPS.create();
    if (g_socket_epoll_lock == nullptr) {
        UBS_VLOG_ERR("create socket epoll rw lock failed\n");
        errno = ENOMEM;
        return -1;
    }
    InitSocketEpollMappers();
    ArraySet<EventPoll>::GetInstance().Init();

    /* step5: backend init */
    result = UBS_BACKEND_INIT();
    if (result != UBS_OK) {
        UBS_VLOG_ERR("backend init failed, ret: %d\n", result);
        return -1;
    }

    /* step5.5: Server/Client shared conn-establishment poll thread pool start (each thread creates its own
     * event fd registered into ConnEventFdTable). Server accept side and client connect side submit to the same
     * pool with unified load balancing. Heavy work is inlined in poll threads; thread count must satisfy
     * throughput constraints. Only the full_async tier needs this pool. */
    if (GlobalSetting::GetConnMode() == ConnMode::FULL_ASYNC) {
        result = ConnDispatcher::Instance().Start(GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM);
        if (result != UBS_OK) {
            UBS_VLOG_WARN("conn dispatcher start failed, ret: %d, fallback to sync conn\n", result);
        }
    }

    /* ExecutorService is a process-wide singleton; per-Acceptor Start/Stop cannot protect its internal
     * started_/workerThreads_ in multi-listener mode, so manage it globally in init/uninit (issue #3) */
    if (GlobalSetting::GetConnMode() == ConnMode::HALF_ASYNC) {
        if (!ExecutorService::GetExecutorService()->Start()) {
            UBS_VLOG_WARN("executor service start failed, half_async accept falls back to sync\n");
        }
    }

    /* step6: register signal handler */
    std::signal(SIGUSR2, ubsocket_handle_signal);

    if (GlobalSetting::UBS_PROF_ENABLE) {
#ifdef URMA_BACKEND_ENABLED
        auto extraProfType = UrmaApi::IsLoaded() ? EXTRA_PROF_URMA : EXTRA_PROF_NONE;
#else
        auto extraProfType = EXTRA_PROF_NONE;
#endif
        result = Profiling::Init(ProfilingTPId::UBSOCKET_PROF_COUNT, GlobalSetting::UBS_PROF_DUMP_PATH.c_str(),
                                 GlobalSetting::UBS_PROF_DUMP_INTERVAL_MIN, extraProfType);
        if (result != UBS_OK) {
            UBS_VLOG_WARN("Profiling is not initialize \n");
        }
    }

#ifdef URMA_BACKEND_ENABLED
    CLIServer::Start();
#endif

    /* last step: set initialized */
    GlobalSetting::UBS_INITED = true;

    /* log establishment mode */
    UBS_VLOG_DEBUG("server-side connection establishment mode: %s",
                   GlobalSetting::ConnModeToStr(GlobalSetting::GetConnMode()));

    /* client: half_async tier falls back to sync on the connect path */
    UBS_VLOG_DEBUG("client-side connection establishment mode: %s",
                   GlobalSetting::ClientAsyncConnectEnabled() ? "full_async" : "sync");

    if (GlobalSetting::UBS_STAT_EXPORT_ENABLE) {
        StatExportWorker::Start(GlobalSetting::UBS_STAT_INTERVAL, GlobalSetting::UBS_STAT_FILE_PATH);
    }
#ifdef UBS_SPLIT_TRACE_ENABLED_COMPILE
    if (GlobalSetting::UBS_SPLIT_TRACE_ENABLED) {
        if ((GlobalSetting::UBS_SPLIT_TRACE_LEVEL & SplitTraceLevel::LEVEL_UBSOCKET) != SplitTraceLevel::LEVEL_NONE) {
            TracePrintThread::Instance().Start();
        }

        if ((GlobalSetting::UBS_SPLIT_TRACE_LEVEL & SplitTraceLevel::LEVEL_URMA) != SplitTraceLevel::LEVEL_NONE) {
#ifdef URMA_BACKEND_ENABLED
            /* liburma 当前无 trace API，no-op；未来 liburma 如新增 trace API 可在此补充 */
#endif
        }
    }
#endif

    return UBS_OK;
}

void ubsocket_uninit()
{
    StatExportWorker::Stop();
    CLIServer::Stop();
    if (GlobalSetting::UBS_PROF_ENABLE) {
        Profiling::Uninit();
    }
#ifdef UBS_SPLIT_TRACE_ENABLED_COMPILE
    /* do trace log destroy */
    if (GlobalSetting::UBS_SPLIT_TRACE_ENABLED) {
        if ((GlobalSetting::UBS_SPLIT_TRACE_LEVEL & SplitTraceLevel::LEVEL_UBSOCKET) != SplitTraceLevel::LEVEL_NONE) {
            TracePrintThread::Instance().Stop();
            ArraySet<Socket>::GetInstance().ForEach([](int, Socket *sock) { TRACE_FLUSH(sock->split_trace_); });
        }

        if ((GlobalSetting::UBS_SPLIT_TRACE_LEVEL & SplitTraceLevel::LEVEL_URMA) != SplitTraceLevel::LEVEL_NONE) {
#ifdef URMA_BACKEND_ENABLED
            /* liburma 无 trace stop API，no-op */
#endif
        }
    }
#endif

    // 用户需要在程序退出时调用 ubsocket_uninit 保证所有的 socket ref 释放，否则会延迟至 ArraySet 单例析构。在 brpc 场
    // 景下，由于 brpc worker 不会主动 join, worker 可能仍会尝试访问 ArraySet<Socket> 或者 ArraySet<EventPoll>
    // server 全异步建链线程池必须先于 socket 资源回收停止：poll 线程与未完成建链的 UrmaConnOps
    // 析构（→ UrmaSocket::UnInitialize）都会访问 urma/mempool 资源，晚于 UrmaBackend::UnInit 停止会触发"释放后仍 poll"。
    // Stop() 幂等，开关关闭时是 no-op。
    ConnDispatcher::Instance().Stop();
    // Join the half_async pool before socket resources are reclaimed: workers hold Acceptor refs and
    // undelivered fds; stopping late would touch freed objects, and no single Acceptor owns Stop anymore.
    ExecutorService::GetExecutorService()->Stop();
    UBS_BACKEND_STOP_TX_ACK_TIMER();
    TxCqePoller::Instance().Stop();
    /*
     * Graceful URMA close before teardown: post a CLOSE WR on every still-open urma socket so the
     * peer receives an orderly EOF. The pending-close registry holds the socket (and the imported
     * target jetty that represents the peer's jetty) alive until the CLOSE send CQE arrives, so an
     * in-flight CLOSE WR is never aborted by an early jetty destroy. UrmaBackend::UnInit() then
     * waits for those CQEs before force-releasing any leftover holds.
     */
    ArraySet<Socket>::GetInstance().ForEach([](int /*fd*/, Socket *sock) {
        if (sock != nullptr && sock->Type() == SocketProtocol::URMA) {
            (void)sock->PostCloseToPeer();
        }
    });
    ArraySet<Socket>::GetInstance().ReleaseAll();
    ArraySet<EventPoll>::GetInstance().ReleaseAll();
    CleanAllSocketEpollMappers();

    UBS_BACKEND_UNINIT();
    return;
}

UBS_API const char *ubsocket_version()
{
    /* log full version */
    std::cout << "full version: " << BuildVersionFull() << std::endl;
    /* return short version */
    return UBS_LIB_VERSION;
}

UBS_API int ubsocket_set_logger(void (*func)(int level, const char *msg, const char *filename, int line))
{
    Logger::Instance().SetExternalLogFunction(func);
    return UBS_OK;
}

UBS_API int ubsocket_set_log_level(int level)
{
    Logger::Instance().SetLogLevel(level);
    UBS_BACKEND_SET_LOG_LEVEL(level);
    return UBS_OK;
}

UBS_API void *ubsocket_iobuf_allocate(size_t size, uint32_t flags)
{
    (void)flags; // 预留标志位，当前未使用
    if (g_zcopy_allocator != nullptr) {
        return g_zcopy_allocator->allocate(size);
    }

    uint32_t type = GlobalSetting::UBS_ALLOWED_PROTOCOL;
    if (type == UBS_PROTOCOL_UB_RM_RTP || type == UBS_PROTOCOL_UB_RC_RTP) {
        // delete at ubsocket_uninit
        g_zcopy_allocator = UBS_BACKEND_GET_ALLOCATOR();
    } else {
        UBS_VLOG_WARN("unknown zcopy allocator type");
        return nullptr;
    }

    if (g_zcopy_allocator == nullptr) {
        return nullptr;
    }
    return g_zcopy_allocator->allocate(size);
}

UBS_API void ubsocket_iobuf_deallocate(void *addr)
{
    if (UNLIKELY(addr == nullptr)) {
        return;
    }
    /* DIRECT/INLINE pool pages are handed to the upper layer as brpc Blocks; route them back to the
     * conn-buf arena instead of the zero-copy allocator. Block::DecRef passes the page head. */
    auto *conn_pool = UBS_BACKEND_GET_CONN_BUF_POOL();
    if (conn_pool != nullptr && conn_pool->FreeBufByAddr(urma::BufDirection::RECV, addr)) {
        return;
    }
    if (LIKELY(g_zcopy_allocator != nullptr)) {
        g_zcopy_allocator->deallocate(addr);
    }
}
