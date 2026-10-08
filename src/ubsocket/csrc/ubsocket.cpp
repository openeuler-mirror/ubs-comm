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

#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_fd_table.h"
#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_signal_handler.h"
#include "common/ubsocket_thread_pool.h"
#include "common/ubsocket_version.h"
#include "core/ubsocket_event_epoll.h"
#include "core/ubsocket_tx_cqe_poller.h"
#include "core/umq/umq_backend.h"
#include "core/umq/umq_setting.h"
#include "include/ubsocket.h"
#include "profiling/probe/probe_manager.h"
#include "profiling/statistics/statistics.h"
#include "profiling/statistics/ubsocket_print_stats_mgr.h"
#include "profiling/trace/ubs_pkt_trace.h"
#include "profiling/trace/ubsocket_trace.h"
#include "ubsocket_struct_helper.h"
#include "under_api/dl_api.h"
#include "under_api/dl_libc_api.h"

using namespace ock::ubs;

UBS_API int ubsocket_init_options(u_init_options_t *options)
{
    if (options == nullptr) {
        errno = EINVAL;
        return UBS_ERROR;
    }

    UBS_SLOG_DEBUG(*options);

    options->allowed_protocol = UBS_PROTOCOL_TCP; /* use raw tcp by default */
    options->async_acceptor_thread_count = 0;     /* tune off by default */
    options->async_connector_thread_count = 0;    /* tune off by default */
    options->async_epoll_thread_count = 1;        /* tune on by default */
    options->lock_ops = nullptr;
    options->rw_lock_ops = nullptr;
    options->sem_ops = nullptr;
    options->rpc_id_ops = nullptr;
    options->tls_ops = nullptr;
    options->poller_ops = nullptr;
    options->acceptor_ops = nullptr;
    return UBS_OK;
}

UBS_API int ubsocket_init(u_init_options_t *options)
{
    if (options == nullptr) {
        errno = EINVAL;
        return UBS_ERROR;
    }

    /* do this under mutex */
    std::lock_guard<std::mutex> guard(GlobalSetting::MUTEX);
    if (GlobalSetting::UBS_INITED) {
        return UBS_OK;
    }

    /* ubsocket_uninit() 是不可逆的进程级收尾：它置位的 UBS_EXITING（MarkExiting）
     * 与 TxCqePoller 的 shutdown_ 闩锁均无法复位，此时重新 init 只会得到"表面成功、
     * 实则无法建链"的半残状态。此处明确拒绝，把"不支持重新初始化"暴露为 API 契约。 */
    if (GlobalSetting::IsExiting()) {
        UBS_VLOG_ERR("ubsocket_init rejected after ubsocket_uninit: re-initialization is not supported\n");
        errno = EPERM;
        return UBS_ERROR;
    }

    /* do initialization */
    /* step1: global setting */
    UBS_VLOG_DEBUG("init global setting");
    GlobalSetting::AddRules();
    GlobalSetting::LoadEnv();

    GlobalSetting::UBS_ALLOWED_PROTOCOL = options->allowed_protocol;
    // 只有当命令行参数非默认值时，才覆盖环境变量的值
    // 0 是默认值，表示用户没有显式设置
    if (options->async_acceptor_thread_count > 0) {
        GlobalSetting::UBS_ACCEPTOR_ASYNC_THREAD_COUNT = options->async_acceptor_thread_count;
    }
    if (options->async_connector_thread_count > 0) {
        GlobalSetting::UBS_CONNECTOR_ASYNC_THREAD_COUNT = options->async_connector_thread_count;
    }
    if (options->async_epoll_thread_count > 0) {
        GlobalSetting::UBS_EPOLL_ASYNC_THREAD_COUNT = options->async_epoll_thread_count;
    }
    if (options->poller_ops != nullptr) {
        GlobalSetting::UBS_POLLER_OPS = options->poller_ops;
    }
    if (options->acceptor_ops != nullptr) {
        GlobalSetting::UBS_ACCEPTOR_OPS = options->acceptor_ops;
    }

    auto result = GlobalSetting::VerifySetting();
    if (result != UBS_OK) {
        UBS_VLOG_ERR("initialize failed as options are invalid");
        errno = EINVAL;
        return UBS_ERROR;
    }

    /* fd 表预扩容：必须排在下面所有会打开 fd、会起线程的步骤之前——进程此刻若还是单线程，扩容是微秒级；
     * 即便已是多线程也只等一次 RCU 宽限期，后面 umq 初始化和建链期间不再扩容。失败只告警，不影响初始化。 */
    (void)PreExpandFdTable(GlobalSetting::UBS_PRE_ALLOC_SYSTEM_FD_NUM);

    /* step2: load under api */
    UBS_VLOG_DEBUG("load under api");
    result = DlApi::Load(LOAD_LIBC | LOAD_UMQ);
    if (result != UBS_OK) {
        errno = EBADF;
        return UBS_ERROR;
    }

    /* step3: register lock */
    UBS_VLOG_DEBUG("register mutex and sem ops");
    (void)LockRegistry::RegisterDefaultOps();

    if (options->lock_ops != nullptr) {
        result = LockRegistry::RegisterLockOps(options->lock_ops);
        if (result != UBS_OK) {
            errno = EBADF;
            return UBS_ERROR;
        }
    }

    if (options->rw_lock_ops != nullptr) {
        result = LockRegistry::RegisterRwLockOps(options->rw_lock_ops);
        if (result != UBS_OK) {
            errno = EBADF;
            return UBS_ERROR;
        }
    }

    if (options->sem_ops != nullptr) {
        result = LockRegistry::RegisterSemOps(options->sem_ops);
        if (result != UBS_OK) {
            errno = EBADF;
            return UBS_ERROR;
        }
    }

    if (options->tls_ops != nullptr) {
        result = TraceRegistry::RegisterTlsOps(options->tls_ops);
        if (result != UBS_OK) {
            errno = EBADF;
            return UBS_ERROR;
        }
    }

    /* step3: socket related initialization */
    ArraySet<Socket>::GetInstance().Init();
    g_socket_epoll_lock = LockRegistry::RW_LOCK_OPS.create();
    ReserveSocketEpollMappers(ArraySet<Socket>::GetInstance().Capacity());
    ArraySet<EventPoll>::GetInstance().Init();

    /* step5: umq backend init */
    //#ifdef UMQ_ADAPTER_BACKEND_ENABLED
    result = umq::UmqBackend::Init();
    if (result != UBS_OK) {
        // ResetBrpcAllocator();
        // SetSocketFdTransMode(SOCKET_FD_TRANS_MODE_TCP);
        UBS_VLOG_ERR("umq backend init failed, ret: %d\n", result);
        return UBS_ERROR;
    }
    //#endif

    UmqApi::umq_exiting_set(false);

    if (g_zcopy_allocator == nullptr && (GlobalSetting::UBS_ALLOWED_PROTOCOL == UBS_PROTOCOL_UB_RM_RTP ||
                                         GlobalSetting::UBS_ALLOWED_PROTOCOL == UBS_PROTOCOL_UB_RC_RTP)) {
        g_zcopy_allocator = new (std::nothrow) umq::UmqZeroCopyAllocator();
    }

    // Init ubsocket async acceptor thread pool
    if (GlobalSetting::AsyncAcceptorEnabled()) {
        auto exec_service = ExecutorService::GetExecutorService();
        if (!exec_service->Start()) {
            UBS_VLOG_ERR("Failed to start ExecutorService for async accept");
        }
    }

    /* step6: register signal handler */
    std::signal(SIGUSR2, ubsocket_handle_signal);

    Profiling::InitClockTimer();
    if (GlobalSetting::UBS_PROF_ENABLE) {
        result = Profiling::Init(ProfilingTPId::UBSOCKET_PROF_COUNT, GlobalSetting::UBS_PROF_DUMP_PATH.c_str(),
                                 GlobalSetting::UBS_PROF_DUMP_INTERVAL_MIN);
        if (result != UBS_OK) {
            UBS_VLOG_WARN("Profiling is not initialize \n");
        }
    }

    if (GlobalSetting::UBS_CLI_ENABLED) {
        (void)Statistics::GlobalStatsMgr::GetGlobalStatsMgr(umq::UmqSetting::UMQ_TRANS_MODE);
    }

    if (GlobalSetting::UBS_PROBE_ENABLED) {
        (void)Statistics::ProbeManager::GetInstance().Start(GlobalSetting::UBS_PROBE_MS, GlobalSetting::UBS_PROBE_BATCH,
                                                            -1);
    }

    /* last step: set initialized */
    GlobalSetting::UBS_INITED = true;

    UBS_VLOG_DEBUG("UBSOCKET_ASYNC_ACCEPT_ENABLE:%d\n", GlobalSetting::AsyncAcceptorEnabled() ? 1 : 0);
    /* do trace log initial */
    if (GlobalSetting::UBS_MONITOR_ENABLE) {
        umq_trans_mode_t transMode = umq::UmqSetting::UMQ_TRANS_MODE;
        Statistics::PrintStatsMgr::StartStatsCollection(GlobalSetting::UBS_MONITOR_INTERVAL,
                                                        GlobalSetting::UBS_MONITOR_FILE_PATH,
                                                        GlobalSetting::UBS_MONITOR_FILE_SIZE_MB, transMode);
    }
    /* SplitTrace: lazy init — memory allocated when feature enabled, not at init */
    if (GlobalSetting::UBS_SPLIT_TRACE_ENABLED) {
        if (GlobalTracePool::Instance().LazyInit()) {
            SplitTraceDrainThread::Instance().Start();
            UBS_VLOG_DEBUG("SplitTrace initialized at ubsocket_init (LazyInit ok, drain thread started)\n");
        } else {
            UBS_VLOG_ERR("SplitTrace LazyInit failed at ubsocket_init (memory allocation error)\n");
        }
    }

    /* Per-packet RX delivery trace (byte-offset bridge); no-op unless
     * UBS_PKT_TRACE_ENABLE is set. Starts its own flush thread. */
    UbsPktTraceStart();

    return UBS_OK;
}

void ubsocket_uninit()
{
    /* 标记进程退出：后续 ReleaseAll(Socket) 会释放 jfc/jetty 等 urma 资源，
     * 但 TX/RX runner 的 worker 线程在 Stop() 通知到达前仍可能 poll 这些
     * 已释放资源。经 umq 接口置位后，umq_ub_poll_fc_tx 等 poll 入口会跳过访问，
     * 避免退出时序竞态导致的 UAF (SEGV in urma_poll_jfc)。 */
    UmqApi::umq_exiting_set(true);
    GlobalSetting::MarkExiting(); /* 本仓拆链路径用（见 RetireSweep / UnbindAndFlushRemoteUmq） */

    if (GlobalSetting::UBS_PROBE_ENABLED) {
        Statistics::ProbeManager::GetInstance().Stop();
    }

    if (GlobalSetting::AsyncAcceptorEnabled()) {
        ExecutorService::GetExecutorService()->Stop();
    }

    if (GlobalSetting::UBS_PROF_ENABLE) {
        Profiling::Uninit();
    }
    /* SplitTrace: stop drain thread, then release pool memory */
    SplitTraceDrainThread::Instance().Stop();
    GlobalTracePool::Instance().DestroyPool();
    /* Per-packet RX delivery trace: stop flush thread (drains remaining). */
    UbsPktTraceStop();
#ifdef UBS_SPLIT_TRACE_ENABLED_COMPILE
    /* do trace log destroy */
    if (GlobalSetting::UBS_SPLIT_TRACE_ENABLED) {
        if ((GlobalSetting::UBS_SPLIT_TRACE_LEVEL & SplitTraceLevel::LEVEL_UBSOCKET) != SplitTraceLevel::LEVEL_NONE) {
            TracePrintThread::Instance().Stop();
            ArraySet<Socket>::GetInstance().ForEach([](int, Socket *sock) { TRACE_FLUSH(sock->GetSplitTrace()); });
        }

        if ((GlobalSetting::UBS_SPLIT_TRACE_LEVEL & SplitTraceLevel::LEVEL_UMQ) != SplitTraceLevel::LEVEL_NONE) {
            UmqApi::umq_stats_trace_stop();
        }
    }
#endif
    if (GlobalSetting::UBS_MONITOR_ENABLE) {
        Statistics::PrintStatsMgr::StopStatsCollection();
    }

    // 用户需要在程序退出时调用 ubsocket_uninit 保证所有的 socket ref 释放，否则会延迟至 ArraySet 单例析构。在 brpc 场
    // 景下，由于 brpc worker 不会主动 join, worker 可能仍会尝试访问 ArraySet<Socket> 或者 ArraySet<EventPoll>
    TxCqePoller::Instance().Stop();
    // 拆除 socket 前先 shutdown 所有 fd：uninit 期间 brpc worker 线程可能仍在 writev，此时 ArraySet
    // 已释放但 fd 仍开，writev 会回退到原生 TCP 把真实数据发到对端(对端 UMQ 模式读不到，导致残留数据
    // 堵住 FIN 检测、socket 泄漏)。shutdown(SHUT_RDWR) 使窗口内 writev 拿到 EPIPE，并立即向对端发 FIN。
    // 注意跳过 listen fd：shutdown 后 accept() 会持续返回 EINVAL，而 brpc 的 accept 循环对非 EAGAIN
    // 错误是 continue 重试，会导致 accept bthread 忙循环；且 listen fd 上 brpc 从不 writev，无收益。
    ArraySet<Socket>::GetInstance().ForEach([](int, Socket *sock) {
        if (sock != nullptr && sock->create_type_ != SOCK_CREATE_TYPE_LISTEN) {
            LibcApi::shutdown(sock->Fd(), SHUT_RDWR);
        }
    });
    ArraySet<Socket>::GetInstance().ReleaseAll();
    ArraySet<EventPoll>::GetInstance().ReleaseAll();
    CleanAllSocketEpollMappers();

    // EpollRunner 是 LeakySingleton, 进程退出时不会自动析构、后台 poller 线程不会自动 join。必须在 umq_uninit 之前
    // 停止这些 runner, 否则线程仍会对已释放的 umq/mempool/tseg 执行 umq_poll, 触发 "mempool tseg not exist"。
    // 注意顺序: TRANSPORT_POOL_TX_RUNNER 必须在 ReleaseAll(Socket) 之后停止, 因为 socket 析构链
    // (UmqSocket::UnInitialize) 会调用其 DelEpollEvent, 而 Stop() 会将 ops_ 置空, 提前 stop 会导致空指针。
    EpollRunnerFactory::GetInstance(EpollRunnerType::SHARE_JFR_RX_RUNNER).Stop();
    EpollRunnerFactory::GetInstance(EpollRunnerType::TRANSPORT_POOL_TX_RUNNER).Stop();
    EpollRunnerFactory::GetInstance(EpollRunnerType::TRANSPORT_POOL_EVENT_RUNNER).Stop();

    if (g_zcopy_allocator != nullptr) {
        delete g_zcopy_allocator;
        g_zcopy_allocator = nullptr;
    }

    umq::UmqBackend::UnInit();

    if (g_socket_epoll_lock != nullptr) {
        LockRegistry::RW_LOCK_OPS.destroy(g_socket_epoll_lock);
        g_socket_epoll_lock = nullptr;
    }

    GlobalSetting::UBS_INITED = false;
    return;
}

UBS_API const char *ubsocket_version()
{
    /* log full version */
    std::cout << "full version: " << UBS_LIB_VERSION_FULL << std::endl;
    /* return short version */
    return UBS_LIB_VERSION;
}

void UmqLogger(int level, char *log_msg)
{
    if (log_msg == nullptr) {
        return;
    }

    // 日志级别转换
    auto new_level = umq_log_level::UMQ_LOG_LEVEL_DEBUG - level;
    int target_level = (new_level <= LogLevel::LEVEL_ERR) ? new_level : LogLevel::LEVEL_ERR;

    // {"EMERG", "ALERT", "CRIT"}级别需要拼接额外前缀 tag
    const char *extra_prefix = nullptr;
    if (new_level > LogLevel::LEVEL_ERR) {
        static const char *OTHER_LEVEL[] = {"EMERG", "ALERT", "CRIT"};
        extra_prefix = OTHER_LEVEL[static_cast<size_t>(level) % (sizeof(OTHER_LEVEL) / sizeof(OTHER_LEVEL[0]))];
    }

    // 解析 [组件名][文件名:函数名:行号] 中的元数据
    const char *first_close = strchr(log_msg, ']');
    const char *second_start = (first_close != nullptr && *(first_close + 1) == '[') ? first_close + 2 : nullptr;
    const char *second_close = second_start != nullptr ? strchr(second_start, ']') : nullptr;
    const char *first_colon = second_close != nullptr ? strchr(second_start, ':') : nullptr;

    // 从 second_close 往前找最后一个冒号（防止函数名中有 :: ）
    const char *last_colon = nullptr;
    if (second_close != nullptr) {
        for (const char *p = second_close - 1; p > second_start; --p) {
            if (*p == ':') {
                last_colon = p;
                break;
            }
        }
    }

    if (first_colon != nullptr && second_close != nullptr && last_colon != nullptr && first_colon <= last_colon &&
        first_colon < second_close) {
        // 元数据完整，剥离 [文件名:函数名:行号]（降级格式 [函数名:行号] 时文件名缺失），
        // 还原结构化 file/function/line
        std::string file;
        std::string function;
        if (first_colon < last_colon) {
            file.assign(second_start, first_colon - second_start);
            function.assign(first_colon + 1, last_colon - (first_colon + 1));
        } else {
            // 降级格式：[函数名:行号]，填充默认文件名标识
            file = "unknown";
            function.assign(second_start, first_colon - second_start);
        }
        int line = std::atoi(last_colon + 1); // 碰到 ']' 自动停止

        // 重新拼接正文：[组件名] + [线程id...日志正文]
        std::string payload;
        if (extra_prefix != nullptr) {
            payload = std::string(extra_prefix) + ", ";
        }
        payload.append(log_msg, first_close - log_msg + 1); // 加上 "[组件名]"
        payload.append(second_close + 1);                   // 加上跳过 "[文件名:函数名:行号]" 后的剩余内容
        UBS_LOG_STREAM_EXT_RAW(target_level, file.c_str(), function.c_str(), line, payload);
        return;
    }

    // 格式不匹配时的直接打印原有信息
    if (extra_prefix != nullptr) {
        std::string payload = std::string(extra_prefix) + ", " + log_msg;
        UBS_LOG_STREAM_RAW(target_level, payload.c_str());
    } else {
        UBS_LOG_STREAM_RAW(target_level, log_msg);
    }
}

void UmqExtLogger(int level, const char *file, const char *function, int line, char *log_msg)
{
    auto new_level = umq_log_level::UMQ_LOG_LEVEL_DEBUG - level;
    if (new_level <= LogLevel::LEVEL_ERR) {
        UBS_LOG_STREAM_EXT_RAW(new_level, file, function, line, log_msg);
    } else {
        static const char *OTHER_LEVEL[] = {"EMERG", "ALERT", "CRIT"};
        size_t otherLevelCnt = sizeof(OTHER_LEVEL) / sizeof(OTHER_LEVEL[0]);
        size_t otherIdx = static_cast<size_t>(level) % otherLevelCnt;
        UBS_LOG_STREAM_EXT_RAW(LogLevel::LEVEL_ERR, file, function, line, OTHER_LEVEL[otherIdx] << ", " << log_msg);
    }
}

UBS_API int ubsocket_set_logger(void (*func)(int level, const char *msg, const char *filename, int line))
{
    Logger::Instance().SetExternalLogFunction(func);
    umq_log_config_t log_cfg = {
        .log_flag = UMQ_LOG_FLAG_LEVEL | UMQ_LOG_FLAG_FUNC,
        .func = UmqLogger,
        .ext_func = nullptr,
        .level = static_cast<umq_log_level_t>(umq_log_level::UMQ_LOG_LEVEL_DEBUG - Logger::Instance().GetLogLevel())};
    return umq_log_config_set(&log_cfg);
}

UBS_API int ubsocket_set_log_level(int level)
{
    Logger::Instance().SetLogLevel(level);
    umq_log_config_t log_cfg = {.log_flag = UMQ_LOG_FLAG_LEVEL,
                                .func = nullptr,
                                .ext_func = nullptr,
                                .level = static_cast<umq_log_level_t>(umq_log_level::UMQ_LOG_LEVEL_DEBUG - level)};
    return umq_log_config_set(&log_cfg);
}

UBS_API void *ubsocket_iobuf_allocate(size_t size, const ubs_iobuf_alloc_option_t *option)
{
    if (g_zcopy_allocator == nullptr) {
        return nullptr;
    }
    return g_zcopy_allocator->allocate(size, option);
}

UBS_API void ubsocket_iobuf_deallocate(void *addr)
{
    if (addr == nullptr || g_zcopy_allocator == nullptr) {
        return;
    }
    g_zcopy_allocator->deallocate(addr);
}