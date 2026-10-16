/*
 *Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 *Description: Provide the utility for umq buffer, iov, etc
 *Author:
 *Create: 2025-09-20
 *Note:
 *History: 2025-09-20
*/
#ifndef STATISTICS_H
#define STATISTICS_H

#include <arpa/inet.h>
#include <limits.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include "cli_message.h"
#include "common/ubsocket_common_includes.h"
#include "core/ubsocket_socket_helper.h"
#include "core/umq/umq_eid_table.h"
#include "core/umq/umq_setting.h"
#include "core/umq/umq_socket.h"
#include "profiling/probe/probe_manager.h"
#include "profiling/stage/ubsocket_stage.h"
#include "profiling/trace/ubsocket_trace.h"
#include "profiling/impl/ubsocket_prof_tracepoint_combiner.h"
#include "profiling/impl/ubsocket_prof_tracepoint_combiner_ext.h"
#include "statistics_statsmgr.h"
#include "umq_api.h"
#include "umq_dfx_api.h"
#include "umq_dfx_types.h"
#include "umq_errno.h"
#include "under_api/dl_libc_api.h"
#include "under_api/dl_umq_api.h"

using namespace ock::ubs;
using ock::ubs::ArraySet;
using ock::ubs::LibcApi;
using ock::ubs::ReadLocker;
using ock::ubs::SocketConnHelper;
using ock::ubs::SocketType;
using ock::ubs::UmqApi;
using ock::ubs::umq::UmqSocket;

namespace Statistics {

class Listener {
public:
    struct __attribute__((packed)) CtrlHead {
        uint16_t m_module_id;
        uint16_t m_cmd_id;
        uint32_t m_error_code;
        uint32_t m_data_size;
    };

    enum RpcAdptCmdType
    {
        UBS_CMD_STATS,
        UBS_CMD_MAX
    };

#ifdef UBSOCKET_UNIT_TEST
    const static uint32_t LISTENER_SEND_RECV_TIMEOUT_MS = 100;
#else
    const static uint32_t LISTENER_SEND_RECV_TIMEOUT_MS = 8000;
#endif
    const static uint32_t MAX_EPOLL_EVENT_NUM = 32;
    const static uint32_t MAX_EPOLL_FD_NUM = 16;
    const static uint32_t CACHE_BUFFER_LEN = 8192;
    const static uint32_t UDS_SUN_PATH_NAME_MAX = 32;
#ifdef UBSOCKET_UNIT_TEST
    const static uint32_t UDS_SEND_RECV_TIMEOUT_S = 1;
#else
    const static uint32_t UDS_SEND_RECV_TIMEOUT_S = 8;
#endif

    class fd_guard {
    public:
        fd_guard() : mfd(-1) {}
        explicit fd_guard(int fd) : mfd(fd) {}

        ~fd_guard()
        {
            if (mfd >= 0) {
                LibcApi::close(mfd);
                mfd = -1;
            }
        }

        fd_guard(const fd_guard &) = delete;
        void operator=(const fd_guard &) = delete;

    private:
        int mfd;
    };

    Listener()
    {
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        // Create an abstract namespace socket name, which is also convenient to calculate string length
        char name[UDS_SUN_PATH_NAME_MAX] = {0};
        int ret = snprintf(name, sizeof(name), "ubscli-%u", (uint32_t)getpid());
        if (ret < 0 || ret >= (int)sizeof(name)) {
            throw std::runtime_error(std::string("Failed to copy unix domain socket name, error ") +
                                     std::to_string(ret));
        }

        //Set the first character to an empty character.
        addr.sun_path[0] = '\0';
        // Copy the name to the ramaining part
        strncpy(addr.sun_path + 1, name, UDS_SUN_PATH_NAME_MAX);

        m_uds_fd = LibcApi::socket(AF_UNIX, SOCK_STREAM, 0);
        if (m_uds_fd < 0) {
            throw std::runtime_error(std::string("Failed to create unix domain socket, ") +
                                     ock::ubs::Func::Error2Str(errno));
        }

        if (LibcApi::bind(m_uds_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            (void)LibcApi::close(m_uds_fd);
            throw std::runtime_error(std::string("Failed to bind unix domain socket, ") +
                                     ock::ubs::Func::Error2Str(errno));
        }

        if (LibcApi::listen(m_uds_fd, 1) < 0) {
            (void)LibcApi::close(m_uds_fd);
            throw std::runtime_error(std::string("Failed to listen unix domain socket, ") +
                                     ock::ubs::Func::Error2Str(errno));
        }
    }

    virtual ~Listener()
    {
        if (m_internal_epoll_enable) {
            if (m_wakeup_fd >= 0) {
                (void)LibcApi::close(m_wakeup_fd);
            }

            if (m_epoll_fd >= 0) {
                (void)LibcApi::close(m_epoll_fd);
            }
        }

        if (m_uds_fd >= 0) {
            (void)LibcApi::close(m_uds_fd);
        }
    }

    int InternalEpollEnable()
    {
        m_epoll_fd = LibcApi::epoll_create(MAX_EPOLL_FD_NUM);
        if (m_epoll_fd < 0) {
            UBS_VLOG_ERR("Failed to create epoll file descriptor\n");
            return -1;
        }

        m_wakeup_fd = eventfd(0, EFD_NONBLOCK);
        if (m_wakeup_fd == -1) {
            UBS_VLOG_ERR("Failed to create wakeup event file descriptor\n");
            goto CLEAN_EPOLL;
        }

        struct epoll_event ev;
        ev.events = EPOLLIN;
        ev.data.fd = m_wakeup_fd;
        if (LibcApi::epoll_ctl(m_epoll_fd, EPOLL_CTL_ADD, m_wakeup_fd, &ev) == -1) {
            UBS_VLOG_ERR("Failed to add epoll event for wakeup event file descriptor\n");
            goto CLEAN_ALL_RESOURCE;
        }

        ev.data.fd = m_uds_fd;
        if (LibcApi::epoll_ctl(m_epoll_fd, EPOLL_CTL_ADD, m_uds_fd, &ev) != 0) {
            UBS_VLOG_ERR("Failed to add epoll control event, %s\n", ock::ubs::Func::Error2Str(errno));
            goto CLEAN_ALL_RESOURCE;
        }

        m_internal_epoll_enable = true;

        return 0;

    CLEAN_ALL_RESOURCE:
        LibcApi::close(m_wakeup_fd);
        m_wakeup_fd = -1;

    CLEAN_EPOLL:
        LibcApi::close(m_epoll_fd);
        m_epoll_fd = -1;

        return -1;
    }

    uint32_t GetSockNum(bool skipListen = false)
    {
        uint32_t sockNum = 0;
        ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
            if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP ||
                (skipListen && sock->create_type_ == SOCK_CREATE_TYPE_LISTEN)) {
                return;
            }
            sockNum++;
        });
        return sockNum;
    }

    void GetAllSocketData(CLISocketData *data, uint32_t sockNum)
    {
        if (data == nullptr) {
            return;
        }
        uint32_t doneNum = 0;
        ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
            if (doneNum >= sockNum) {
                return;
            }
            if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP ||
                sock->create_type_ == SOCK_CREATE_TYPE_LISTEN) {
                return;
            }
            data->socketId = fd;
            ((UmqSocket *)sock)->GetSocketCLIData(data);
            data += 1;
            doneNum += 1;
        });
    }

    void GetAllProbeData(std::vector<CLIProbeData> &outDataVec)
    {
        Statistics::ProbeManager::GetInstance().GetCLIProbeData(outDataVec);
    }

    void GetAllFlowControlData(CLIFlowControlData *data, uint32_t sockNum)
    {
        uint32_t doneNum = 0;
        ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
            if (doneNum >= sockNum) {
                return;
            }
            if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP ||
                sock->create_type_ == SOCK_CREATE_TYPE_LISTEN) {
                return;
            }
            data->socketId = fd;
            ((UmqSocket *)sock)->GetSocketFlowControlData(data);
            data += 1;
            doneNum += 1;
        });
    }

    void GetAllQbufPoolData(CLIQbufPoolData *data, uint32_t sockNum)
    {
        if (data == nullptr) {
            return;
        }
        uint32_t doneNum = 0;
        ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
            if (doneNum >= sockNum) {
                return;
            }
            if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP) {
                return;
            }
            data->socketId = fd;
            ((UmqSocket *)sock)->GetSocketQbufPoolData(data);
            data += 1;
            doneNum += 1;
        });
    }

    void GetAllUmqInfoData(CLIUmqInfoData *data, uint32_t sockNum)
    {
        if (data == nullptr) {
            return;
        }
        uint32_t doneNum = 0;
        ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
            if (doneNum >= sockNum) {
                return;
            }
            if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP ||
                sock->create_type_ == SOCK_CREATE_TYPE_LISTEN) {
                return;
            }
            data->socketId = fd;
            ((UmqSocket *)sock)->GetSocketUmqInfoData(data);
            data += 1;
            doneNum += 1;
        });
    }

    void GetAllIoPacketData(CLIIoPacketData *data, uint32_t sockNum)
    {
        if (data == nullptr) {
            return;
        }
        uint32_t doneNum = 0;
        ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
            if (doneNum >= sockNum) {
                return;
            }
            if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP ||
                sock->create_type_ == SOCK_CREATE_TYPE_LISTEN) {
                return;
            }
            data->socketId = fd;
            ((UmqSocket *)sock)->GetSocketIoPacketData(data);
            data += 1;
            doneNum += 1;
        });
    }

    void GetAllUmqPerfData(CLIUmqPerfData *data, uint32_t sockNum)
    {
        if (data == nullptr) {
            return;
        }

        uint32_t doneNum = 0;
        ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
            if (doneNum >= sockNum) {
                return;
            }
            if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP ||
                sock->create_type_ == SOCK_CREATE_TYPE_LISTEN) {
                return;
            }
            data->socketId = fd;
            ((UmqSocket *)sock)->GetSocketUmqPerfData(data);
            data += 1;
            doneNum += 1;
        });
    }

    void GetAllTxStatData(CLITxStatData *data, uint32_t sockNum)
    {
        if (data == nullptr) {
            return;
        }
        uint32_t doneNum = 0;
        ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
            if (doneNum >= sockNum) {
                return;
            }
            if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP ||
                sock->create_type_ == SOCK_CREATE_TYPE_LISTEN) {
                return;
            }
            data->socketId = fd;
            auto *umqSock = static_cast<UmqSocket *>(sock);
            auto *txc = umqSock->GetUmqTxOps()->GetTxStatCounters();
            if (txc != nullptr) {
                memcpy(data->post_err, const_cast<const uint32_t *>(txc->post_err), sizeof(data->post_err));
                memcpy(data->cqe_err, const_cast<const uint32_t *>(txc->cqe_err), sizeof(data->cqe_err));
            } else {
                memset(data->post_err, 0, sizeof(data->post_err));
                memset(data->cqe_err, 0, sizeof(data->cqe_err));
            }
            data += 1;
            doneNum += 1;
        });
    }

    void GetAllRxStatData(CLIRxStatData *data, uint32_t sockNum)
    {
        if (data == nullptr) {
            return;
        }
        uint32_t doneNum = 0;
        ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
            if (doneNum >= sockNum) {
                return;
            }
            if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP ||
                sock->create_type_ == SOCK_CREATE_TYPE_LISTEN) {
                return;
            }
            data->socketId = fd;
            auto *umqSock = static_cast<UmqSocket *>(sock);
            auto *rxc = umqSock->GetUmqRxOps()->GetRxStatCounters();
            if (rxc != nullptr) {
                memcpy(data->poll_err, const_cast<const uint32_t *>(rxc->poll_err), sizeof(data->poll_err));
                memcpy(data->cqe_err, const_cast<const uint32_t *>(rxc->cqe_err), sizeof(data->cqe_err));
                memcpy(data->dataset_err, const_cast<const uint32_t *>(rxc->dataset_err),
                       sizeof(data->dataset_err));
            } else {
                memset(data->poll_err, 0, sizeof(data->poll_err));
                memset(data->cqe_err, 0, sizeof(data->cqe_err));
                memset(data->dataset_err, 0, sizeof(data->dataset_err));
            }
            data += 1;
            doneNum += 1;
        });
    }

    void Poll(void)
    {
        struct epoll_event events[MAX_EPOLL_EVENT_NUM];
        // Do not set a timeout to reduce the core usage of the listening thread.
        int ev_num = LibcApi::epoll_wait(m_epoll_fd, events, MAX_EPOLL_EVENT_NUM, -1);
        if (ev_num == -1) {
            UBS_VLOG_ERR("epoll_wait() failed in statistics poll, epfd: %d, maxevents: %d, timeout: %d, error: %d, "
                         "errmsg: %s\n",
                         m_epoll_fd, MAX_EPOLL_EVENT_NUM, -1, errno, ock::ubs::Func::Error2Str(errno));
            return;
        }

        ProcessEpollEvents(events, ev_num);
    }

    // 处理 Epoll 事件。当返回 false 时表示 polling 线程正在退出。通常这意味着
    // ubsocket_uninit() 已经被调用.
    virtual bool ProcessEpollEvents(const struct epoll_event *events, const int evNum)
    {
        for (int i = 0; i < evNum; i++) {
            if (events[i].data.fd == m_wakeup_fd) {
                /* The current epoll event reported from the wakeup fd only indicates that
                 * the program needs to exit as soon as possible, so it directly returns. */
                AckWakeupEpoll();
                return false;
            }
            if (events[i].data.fd == m_uds_fd) {
                Process(events[i].events);
            }
        }
        return true;
    }

    void DealDelayOperation(CLIDelayHeader &delayHeader, std::string &outTracePointStr, CLIControlHeader header,
                            const std::string &pathPayload = "")
    {
        int ret = UBS_OK;
        switch (header.mType) {
            case CLITypeParam::PROF_OP_QUERY: {
                /* Title follows the data: prepend the column title matching this
                 * process's prof mode (7 cols fast / 9 cols ext), so CLI output is
                 * always identical to the dump file's column layout. */
                std::ostringstream titleOss;
                if (GlobalSetting::UBS_PROF_MODE == "ext") {
                    profiling::WriteTracePointTitleExt(titleOss);
                } else {
                    profiling::WriteTracePointTitle(titleOss);
                }
                outTracePointStr = titleOss.str();

                ret = Profiling::Combine(outTracePointStr);
                delayHeader.tracePointDataSize = outTracePointStr.size();
                if (ret != UBS_OK) {
                    UBS_VLOG_WARN("Cli request profiling combine is not completed.");
                }
                break;
            }
            case CLITypeParam::PROF_OP_RESET:
                Profiling::Reset();
                break;
            case CLITypeParam::PROF_OP_ENABLE:
                ret = Profiling::Init(ProfilingTPId::UBSOCKET_PROF_COUNT, GlobalSetting::UBS_PROF_DUMP_PATH.c_str(),
                                      GlobalSetting::UBS_PROF_DUMP_INTERVAL_MIN);
                if (ret != UBS_OK) {
                    UBS_VLOG_WARN("Profiling is not initialize.");
                    delayHeader.retCode = -1;
                } else {
                    GlobalSetting::UBS_PROF_ENABLE = true;
                }
                break;
            case CLITypeParam::PROF_OP_DISABLE:
                Profiling::Uninit();
                GlobalSetting::UBS_PROF_ENABLE = false;
                break;
            case CLITypeParam::PROF_OP_INTERVAL: {
                uint16_t newInterval = static_cast<uint16_t>(header.mValue);
                /* 范围须与 DumpThread 的 clamp 及环境变量校验规则(1~5)一致；
                 * 越界直接拒绝，避免写入后被 DumpThread 静默回退默认值造成"不生效"；
                 * 非整数（如 1.1 经异常路径到达）截断后会静默降级成 1，须显式拒绝 */
                if (newInterval < 1 || newInterval > 5 ||
                    static_cast<double>(newInterval) != header.mValue) {
                    delayHeader.retCode = -1;
                    UBS_VLOG_WARN("Invalid prof dump interval: %u, must be an integer in 1~5 minutes.",
                                  newInterval);
                    break;
                }
                GlobalSetting::UBS_PROF_DUMP_INTERVAL_MIN = newInterval;
                break;
            }
            case CLITypeParam::PROF_OP_PATH: {
                std::string newPath = pathPayload;
                if (!newPath.empty()) {
                    std::lock_guard<std::mutex> lock(GlobalSetting::ProfDumpMutex);
                    GlobalSetting::UBS_PROF_DUMP_PATH = newPath;
                }
                break;
            }
            case CLITypeParam::PROF_OP_MODE: {
                std::string newMode = pathPayload;
                if (newMode != "fast" && newMode != "ext") {
                    delayHeader.retCode = -1;
                    UBS_VLOG_WARN("Invalid prof mode: %s, expected 'fast' or 'ext'", newMode.c_str());
                    break;
                }
                if (GlobalSetting::UBS_PROF_MODE == newMode) {
                    break; // 模式未变化，幂等返回
                }
                GlobalSetting::UBS_PROF_MODE = newMode;
                if (GlobalSetting::UBS_PROF_ENABLE) {
                    /* 已在运行 → Uninit + 按新模式重新 Init。
                     * Uninit 先置 ubsocket_prof_enabled=0，切换窗口内打点静默，不会访问已析构的 tracer。 */
                    Profiling::Uninit();
                    ret = Profiling::Init(ProfilingTPId::UBSOCKET_PROF_COUNT,
                                          GlobalSetting::UBS_PROF_DUMP_PATH.c_str(),
                                          GlobalSetting::UBS_PROF_DUMP_INTERVAL_MIN);
                    if (ret != UBS_OK) {
                        GlobalSetting::UBS_PROF_ENABLE = false; /* 兜底：re-init 失败等同 disable */
                        delayHeader.retCode = -1;
                        UBS_VLOG_WARN("Profiling re-init with mode %s failed.", newMode.c_str());
                    }
                }
                /* 未启用时只更新 GlobalSetting，下次 enable 按新模式生效 */
                break;
            }
            case CLITypeParam::INVALID:
            default:
                delayHeader.retCode = -1;
                UBS_VLOG_WARN("OpType error for trace operation.");
                break;
        }
    }

    void ProcessDelayRequest(int fd, CLIMessage &msg, CLIControlHeader header)
    {
        std::string pathPayload;
        if ((header.mType == CLITypeParam::PROF_OP_PATH || header.mType == CLITypeParam::PROF_OP_MODE) &&
            header.mDataSize > 0 && header.mDataSize <= PATH_MAX) {
            std::vector<char> pathBuf(header.mDataSize + 1, '\0');
            if (SocketConnHelper::RecvSocketData(fd, pathBuf.data(), header.mDataSize,
                                                  LISTENER_SEND_RECV_TIMEOUT_MS) == static_cast<ssize_t>(header.mDataSize)) {
                pathPayload = std::string(pathBuf.data());
            }
        }

        CLIDelayHeader delayHeader{};
        std::string outTracePointStr;
        DealDelayOperation(delayHeader, outTracePointStr, header, pathPayload);
        uint32_t headerSize = sizeof(CLIDelayHeader);
        uint32_t traceDataSize = outTracePointStr.size();
        uint32_t totalSize = headerSize + traceDataSize;
        // malloc mem base on socket cnt
        if (!msg.AllocateIfNeed(totalSize)) {
            UBS_VLOG_ERR("Failed to alloc reponsese memory.");
            return;
        }
        msg.ResetBuf();
        // collect data
        memcpy(msg.Data(), &delayHeader, headerSize);

        if (delayHeader.tracePointDataSize > 0) {
            uint8_t *data = reinterpret_cast<uint8_t *>(msg.Data()) + sizeof(CLIDelayHeader);
            memcpy(data, outTracePointStr.c_str(), traceDataSize);
        }
        header.Reset();
        header.mDataSize = totalSize;
        if (delayHeader.retCode != 0) {
            header.mErrorCode = CLIErrorCode::INTERNAL_ERROR;
        }
        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send CLIControlHeader.");
            return;
        }

        if (SocketConnHelper::SendSocketData(fd, msg.Data(), totalSize, LISTENER_SEND_RECV_TIMEOUT_MS) != totalSize) {
            UBS_VLOG_ERR("Failed to send CLISocketData.");
            return;
        }
    }

    void GetUmqPoolStats(CLIDataHeader &header)
    {
        uint64_t umqHandle = GetFirstUmqHandle();
        if (umqHandle == UMQ_INVALID_HANDLE) {
            UBS_VLOG_ERR("umqHandle is INVALID, skipping pool stats\n");
            return;
        }

        umq_transport_pool_stats_t transportPoolStats{};
        int poolGetRet = umq_stats_transport_pool_get(umqHandle, &transportPoolStats);
        if (poolGetRet != 0) {
            UBS_VLOG_ERR("umq_stats_transport_pool_get failed, ret: %d\n", poolGetRet);
            return;
        }

        header.poolTotalNum = transportPoolStats.total_num;
        header.poolAvailableNum = transportPoolStats.global_num + transportPoolStats.cache_num;
        header.poolInUseNum = transportPoolStats.in_use_num;
    }

    void ProcessStatRequest(int fd, CLIMessage &msg, CLIControlHeader &header)
    {
        // collect socket count
        uint32_t headerSize = sizeof(CLIDataHeader);
        uint32_t sockNum = GetSockNum(true);
        uint32_t sockDataSize = sockNum * sizeof(CLISocketData);
        uint32_t totalSize = headerSize + sockDataSize;
        // malloc mem base on socket cnt
        if (!msg.AllocateIfNeed(totalSize)) {
            UBS_VLOG_ERR("Failed to alloc response memory\n");
            return;
        }
        msg.ResetBuf();
        CLIDataHeader CLIheader{};
        CLIheader.socketNum = sockNum;
        CLIheader.connNum = StatsMgr::GetConnCount();
        CLIheader.activeConn = StatsMgr::GetActiveConnCount();
        CLIheader.reTxCount = StatsMgr::GetReTxCount();
        GetUmqPoolStats(CLIheader);
        // collect data
        memcpy(msg.Data(), &CLIheader, headerSize);

        uint8_t *data = reinterpret_cast<uint8_t *>(msg.Data()) + sizeof(CLIDataHeader);
        GetAllSocketData(reinterpret_cast<CLISocketData *>(data), sockNum);
        header.Reset();
        header.mDataSize = totalSize;
        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send CLIControlHeader\n");
            return;
        }

        if (SocketConnHelper::SendSocketData(fd, msg.Data(), totalSize, LISTENER_SEND_RECV_TIMEOUT_MS) != totalSize) {
            UBS_VLOG_ERR("Failed to send CLISocketData\n");
            return;
        }
    }

    void ProcessFlowControlRequest(int fd, CLIMessage &msg, CLIControlHeader &header)
    {
        // collect socket count
        uint32_t headerSize = sizeof(CLIDataHeader);
        uint32_t sockNum = GetSockNum();
        uint32_t sockDataSize = sockNum * sizeof(CLIFlowControlData);
        uint32_t totalSize = headerSize + sockDataSize;
        // malloc mem base on socket cnt
        if (!msg.AllocateIfNeed(totalSize)) {
            UBS_VLOG_ERR("Failed to alloc response memory\n");
            return;
        }
        msg.ResetBuf();
        CLIDataHeader CLIheader{};
        CLIheader.socketNum = sockNum;
        CLIheader.connNum = StatsMgr::GetConnCount();
        CLIheader.activeConn = StatsMgr::GetActiveConnCount();
        CLIheader.reTxCount = StatsMgr::GetReTxCount();
        GetUmqPoolStats(CLIheader);
        // collect data
        memcpy(msg.Data(), &CLIheader, headerSize);

        uint8_t *data = reinterpret_cast<uint8_t *>(msg.Data()) + sizeof(CLIDataHeader);
        GetAllFlowControlData(reinterpret_cast<CLIFlowControlData *>(data), sockNum);
        header.Reset();
        header.mDataSize = totalSize;
        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send CLIControlHeader\n");
            return;
        }

        if (SocketConnHelper::SendSocketData(fd, msg.Data(), totalSize, LISTENER_SEND_RECV_TIMEOUT_MS) != totalSize) {
            UBS_VLOG_ERR("Failed to send CLIFlowControlData\n");
            return;
        }
    }

    void ProcessProbeRequest(int fd, CLIMessage &msg, CLIControlHeader &header)
    {
        // 1. 获取数据
        std::vector<CLIProbeData> probeDataList;
        GetAllProbeData(probeDataList);

        uint32_t sockNum = static_cast<uint32_t>(probeDataList.size());

        // 2. 计算大小并分配内存
        uint32_t headerSize = sizeof(CLIProbeHeader);
        uint32_t sockDataSize = sockNum * sizeof(CLIProbeData);
        uint32_t totalSize = headerSize + sockDataSize;

        if (!msg.AllocateIfNeed(totalSize)) {
            UBS_VLOG_ERR("Failed to alloc response memory\n");
            return;
        }
        msg.ResetBuf();

        // 3. 填充 Header
        CLIProbeHeader cliHeader{};
        cliHeader.socketNum = sockNum;

        // 拷贝 Header
        memcpy(msg.Data(), &cliHeader, headerSize);

        // 4. 填充 Data 利用 vector 的连续内存特性，可以直接内存拷贝
        uint8_t *dataPtr = reinterpret_cast<uint8_t *>(msg.Data()) + sizeof(CLIProbeHeader);

        if (sockNum > 0) {
            // 一次性把整个数组拷贝过去，效率最高
            memcpy(dataPtr, probeDataList.data(), sockDataSize);
        }

        // 5. 发送数据
        header.Reset();
        header.mDataSize = totalSize;

        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send CLIControlHeader\n");
            return;
        }

        if (SocketConnHelper::SendSocketData(fd, msg.Data(), totalSize, LISTENER_SEND_RECV_TIMEOUT_MS) != totalSize) {
            UBS_VLOG_ERR("Failed to send payload data\n");
            return;
        }
    }

    void ProcessProbeControl(int fd, CLIControlHeader &header, bool enable)
    {
        if (enable) {
            GlobalSetting::UBS_PROBE_ENABLED = true;
            ProbeManager::GetInstance().Start(
                GlobalSetting::UBS_PROBE_MS, GlobalSetting::UBS_PROBE_BATCH, -1);
            UBS_VLOG_DEBUG("Probe dynamically enabled (interval=%u ms, batch=%u)\n",
                           GlobalSetting::UBS_PROBE_MS, GlobalSetting::UBS_PROBE_BATCH);
        } else {
            ProbeManager::GetInstance().Stop();
            GlobalSetting::UBS_PROBE_ENABLED = false;
            UBS_VLOG_DEBUG("Probe dynamically disabled\n");
        }

        header.mErrorCode = CLIErrorCode::OK;
        header.mDataSize = 0;
        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send CLIControlHeader\n");
        }
    }

    void ProcessProbeDumpPath(int fd, CLIControlHeader &header)
    {
        std::string pathPayload;
        if (header.mDataSize > 0 && header.mDataSize <= PATH_MAX) {
            std::vector<char> pathBuf(header.mDataSize + 1, '\0');
            if (SocketConnHelper::RecvSocketData(fd, pathBuf.data(), header.mDataSize,
                                                  LISTENER_SEND_RECV_TIMEOUT_MS) == static_cast<ssize_t>(header.mDataSize)) {
                pathPayload = std::string(pathBuf.data());
            }
        }

        if (!pathPayload.empty()) {
            std::lock_guard<std::mutex> lock(GlobalSetting::ProbeDumpMutex);
            GlobalSetting::UBS_PROBE_DUMP_PATH = pathPayload;
            UBS_VLOG_DEBUG("Probe dump path set to %s\n", pathPayload.c_str());
        }

        header.mErrorCode = CLIErrorCode::OK;
        header.mDataSize = 0;
        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader),
                                             LISTENER_SEND_RECV_TIMEOUT_MS) != sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send CLIControlHeader\n");
        }
    }

    static bool IsSameEid(const umq_eid_t &a, const umq_eid_t &b)
    {
        return memcmp(a.raw, b.raw, UMQ_EID_SIZE) == 0;
    }

    // 根据 EID 对在本进程连接中查找匹配的 socket。返回匹配的第一个 socket 的 Ref 引用，未找到返回空 Ref
    SocketPtr GetSocketByEidPair(const umq_eid_t &src, const umq_eid_t &dst)
    {
        SocketPtr result;
        ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
            if (result != nullptr || sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP) {
                return;
            }
            const SocketExt *ext = sock->ExtOrNull();
            const umq::PeerEidTable::Entry *eids =
                ext != nullptr
                    ? static_cast<const umq::PeerEidTable::Entry *>(ext->eids_entry.load(std::memory_order_acquire))
                    : nullptr;
            if (eids == nullptr) {
                /* 建链未完成/条目分配失败/TCP socket：无 EID 快照可比对 */
                return;
            }
            if ((IsSameEid(src, eids->conn_eid) && IsSameEid(dst, eids->peer_eid)) ||
                (IsSameEid(src, eids->peer_eid) && IsSameEid(dst, eids->conn_eid)) ||
                (IsSameEid(src, eids->bonding_eid) && IsSameEid(dst, eids->peer_bonding_eid)) ||
                (IsSameEid(src, eids->peer_bonding_eid) && IsSameEid(dst, eids->bonding_eid))) {
                result = SocketPtr(sock);
            }
        });
        return result;
    }

    void ProcessTopoRequest(int fd, CLIControlHeader &header)
    {
        // 前置校验：EID 对不在本进程连接内 → 直接回空列表（客户端显示无数据），不发起 tpsa 查询
        if (GetSocketByEidPair(header.srcEid, header.dstEid) == nullptr) {
            umq_route_list_t emptyList{};
            if (SocketConnHelper::SendSocketData(fd, &emptyList, sizeof(umq_route_list_t),
                                                 LISTENER_SEND_RECV_TIMEOUT_MS) != sizeof(umq_route_list_t)) {
                UBS_VLOG_ERR("Failed to send umq route list\n");
            }
            return;
        }

        umq_route_key_t route{};
        route.src_bonding_eid = header.srcEid;
        route.dst_bonding_eid = header.dstEid;
        route.tp_type = UMQ_TP_TYPE_RTP;

        umq_route_list_t route_list;
        int ret = UmqApi::umq_get_route_list(&route, UMQ_TRANS_MODE_UB, &route_list);
        if (ret != 0) {
            UBS_VLOG_ERR("Failed to get urma topo\n");
            return;
        }
        umq_route_list_t filteredList{};
        uint32_t filterNum = 0;
        for (uint32_t i = 0; i < route_list.route_num; ++i) {
            filteredList.routes[filterNum++] = route_list.routes[i];
        }

        filteredList.route_num = filterNum;
        if (filteredList.route_num == 0) {
            UBS_VLOG_ERR("Failed to get urma topo is zero\n");
            return;
        }

        if (SocketConnHelper::SendSocketData(fd, &filteredList, sizeof(umq_route_list_t),
                                             LISTENER_SEND_RECV_TIMEOUT_MS) != sizeof(umq_route_list_t)) {
            UBS_VLOG_ERR("Failed to send umq route list\n");
        }

        return;
    }

    void ProcessQbufPoolRequest(int fd, CLIMessage &msg, CLIControlHeader &header)
    {
        // collect socket count
        uint32_t headerSize = sizeof(CLIDataHeader);
        uint32_t sockNum = GetSockNum();
        uint32_t sockDataSize = sockNum * sizeof(CLIQbufPoolData);
        uint32_t totalSize = headerSize + sockDataSize;
        // malloc mem base on socket cnt
        if (!msg.AllocateIfNeed(totalSize)) {
            UBS_VLOG_ERR("Failed to alloc response memory\n");
            return;
        }
        msg.ResetBuf();
        CLIDataHeader CLIheader{};
        CLIheader.socketNum = sockNum;
        CLIheader.connNum = StatsMgr::GetConnCount();
        CLIheader.activeConn = StatsMgr::GetActiveConnCount();
        GetUmqPoolStats(CLIheader);
        // collect data
        memcpy(msg.Data(), &CLIheader, headerSize);

        uint8_t *data = reinterpret_cast<uint8_t *>(msg.Data()) + sizeof(CLIDataHeader);
        GetAllQbufPoolData(reinterpret_cast<CLIQbufPoolData *>(data), sockNum);
        header.Reset();
        header.mDataSize = totalSize;
        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send CLIControlHeader\n");
            return;
        }

        if (SocketConnHelper::SendSocketData(fd, msg.Data(), totalSize, LISTENER_SEND_RECV_TIMEOUT_MS) != totalSize) {
            UBS_VLOG_ERR("Failed to send CLIQbufPoolData\n");
            return;
        }
    }

    void ProcessUmqInfoRequest(int fd, CLIMessage &msg, CLIControlHeader &header)
    {
        // collect socket count
        uint32_t headerSize = sizeof(CLIDataHeader);
        uint32_t sockNum = GetSockNum();
        uint32_t sockDataSize = sockNum * sizeof(CLIUmqInfoData);
        uint32_t totalSize = headerSize + sockDataSize;
        // malloc mem base on socket cnt
        if (!msg.AllocateIfNeed(totalSize)) {
            UBS_VLOG_ERR("Failed to alloc response memory\n");
            return;
        }
        msg.ResetBuf();
        CLIDataHeader CLIheader{};
        CLIheader.socketNum = sockNum;
        CLIheader.connNum = StatsMgr::GetConnCount();
        CLIheader.activeConn = StatsMgr::GetActiveConnCount();
        GetUmqPoolStats(CLIheader);
        // collect data
        memcpy(msg.Data(), &CLIheader, headerSize);

        uint8_t *data = reinterpret_cast<uint8_t *>(msg.Data()) + sizeof(CLIDataHeader);
        GetAllUmqInfoData(reinterpret_cast<CLIUmqInfoData *>(data), sockNum);
        header.Reset();
        header.mDataSize = totalSize;
        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send CLIControlHeader\n");
            return;
        }

        if (SocketConnHelper::SendSocketData(fd, msg.Data(), totalSize, LISTENER_SEND_RECV_TIMEOUT_MS) != totalSize) {
            UBS_VLOG_ERR("Failed to send CLIUmqInfoData\n");
            return;
        }
    }

    void ProcessIoRequest(int fd, CLIMessage &msg, CLIControlHeader &header)
    {
        // collect socket count
        uint32_t headerSize = sizeof(CLIDataHeader);
        uint32_t sockNum = GetSockNum();
        uint32_t sockDataSize = sockNum * sizeof(CLIIoPacketData);
        uint32_t totalSize = headerSize + sockDataSize;
        // malloc mem base on socket cnt
        if (!msg.AllocateIfNeed(totalSize)) {
            UBS_VLOG_ERR("Failed to alloc response memory\n");
            return;
        }
        msg.ResetBuf();
        CLIDataHeader CLIheader{};
        CLIheader.socketNum = sockNum;
        CLIheader.connNum = StatsMgr::GetConnCount();
        CLIheader.activeConn = StatsMgr::GetActiveConnCount();
        GetUmqPoolStats(CLIheader);
        // collect data
        memcpy(msg.Data(), &CLIheader, headerSize);

        uint8_t *data = reinterpret_cast<uint8_t *>(msg.Data()) + sizeof(CLIDataHeader);
        GetAllIoPacketData(reinterpret_cast<CLIIoPacketData *>(data), sockNum);
        header.Reset();
        header.mDataSize = totalSize;
        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send CLIControlHeader\n");
            return;
        }

        if (SocketConnHelper::SendSocketData(fd, msg.Data(), totalSize, LISTENER_SEND_RECV_TIMEOUT_MS) != totalSize) {
            UBS_VLOG_ERR("Failed to send CLIIoPacketData\n");
            return;
        }
    }

    void ProcessSplitTraceRequest(int fd, CLIMessage &msg, CLIControlHeader &header)
    {
        (void)msg;
        if (header.mType == CLITypeParam::SPLIT_TRACE_OP_SET_SAMPLE_RATE) {
            uint32_t rate = static_cast<uint32_t>(header.mValue);
            if (rate >= 1 && rate <= 1000) {
                GlobalSetting::UBS_SPLIT_TRACE_SAMPLE_RATE = rate;
                UBS_VLOG_INFO("SplitTrace sample-rate set to %u via CLI\n", rate);
            } else {
                UBS_VLOG_ERR("SplitTrace sample-rate %u out of range (1~1000)\n", rate);
            }
        } else if (header.mType == CLITypeParam::SPLIT_TRACE_OP_SET_DRAIN_INTERVAL) {
            uint32_t interval = static_cast<uint32_t>(header.mValue);
            if (interval >= 1 && interval <= 10000) {
                GlobalSetting::UBS_SPLIT_TRACE_DRAIN_INTERVAL_MS = interval;
                UBS_VLOG_INFO("SplitTrace drain-interval set to %u ms via CLI\n", interval);
            } else {
                UBS_VLOG_ERR("SplitTrace drain-interval %u out of range (1~10000)\n", interval);
            }
        } else {
            bool enable = header.GetSwitch(CLISwitchPosition::IS_TRACE_ENABLE);
            bool wasEnabled = GlobalSetting::UBS_SPLIT_TRACE_ENABLED;
            GlobalSetting::UBS_SPLIT_TRACE_ENABLED = enable;

            if (enable && !wasEnabled) {
                if (GlobalTracePool::Instance().LazyInit()) {
                    SplitTraceDrainThread::Instance().Start();
                    UBS_VLOG_INFO("SplitTrace enabled via CLI (was disabled)\n");
                } else {
                    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
                    UBS_VLOG_ERR("SplitTrace LazyInit failed, memory allocation error\n");
                }
            } else if (!enable && wasEnabled) {
                SplitTraceDrainThread::Instance().Stop();
                UBS_VLOG_INFO("SplitTrace disabled via CLI (was enabled)\n");
            }
        }

        header.Reset();
        header.mDataSize = 0;
        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader),
                                             LISTENER_SEND_RECV_TIMEOUT_MS) != sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send SplitTrace CLI response\n");
        }
    }

    void ProcessStageRequest(int fd, CLIMessage &msg, CLIControlHeader &header)
    {
        (void)msg;
        if (header.mType == CLITypeParam::STAGE_OP_ENABLE) {
            if (!GlobalSetting::UBS_TMP_LOG_ENABLED) {
                GlobalSetting::UBS_TMP_LOG_ENABLED = true;
                StageStart();
                UBS_VLOG_INFO("Stage profiling enabled via CLI\n");
            }
        } else if (header.mType == CLITypeParam::STAGE_OP_DISABLE) {
            if (GlobalSetting::UBS_TMP_LOG_ENABLED) {
                GlobalSetting::UBS_TMP_LOG_ENABLED = false;
                UBS_VLOG_INFO("Stage profiling disabled via CLI\n");
            }
        } else {
            UBS_VLOG_ERR("Invalid stage op type %u\n", static_cast<uint32_t>(header.mType));
            header.Reset();
            header.mErrorCode = CLIErrorCode::INTERNAL_ERROR;
            if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader),
                                                 LISTENER_SEND_RECV_TIMEOUT_MS) != sizeof(CLIControlHeader)) {
                UBS_VLOG_ERR("Failed to send Stage CLI response\n");
            }
            return;
        }
        /* 通过 mValue 回带操作后的开关状态 */
        header.Reset();
        header.mDataSize = 0;
        header.mValue = GlobalSetting::UBS_TMP_LOG_ENABLED ? 1.0 : 0.0;
        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader),
                                             LISTENER_SEND_RECV_TIMEOUT_MS) != sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send Stage CLI response\n");
        }
    }

    void ProcessUmqRequest(int fd, CLIMessage &msg, CLIControlHeader &header)
    {
        // collect socket count
        uint32_t headerSize = sizeof(CLIDataHeader);
        uint32_t sockNum = GetSockNum();
        uint32_t sockDataSize = sockNum * sizeof(CLIUmqPerfData);
        uint32_t totalSize = headerSize + sockDataSize;
        // malloc mem base on socket cnt
        if (!msg.AllocateIfNeed(totalSize)) {
            UBS_VLOG_ERR("Failed to alloc response memory\n");
            return;
        }
        msg.ResetBuf();
        CLIDataHeader CLIheader{};
        CLIheader.socketNum = sockNum;
        CLIheader.connNum = StatsMgr::GetConnCount();
        CLIheader.activeConn = StatsMgr::GetActiveConnCount();
        GetUmqPoolStats(CLIheader);
        // collect data
        memcpy(msg.Data(), &CLIheader, headerSize);

        uint8_t *data = reinterpret_cast<uint8_t *>(msg.Data()) + sizeof(CLIDataHeader);
        GetAllUmqPerfData(reinterpret_cast<CLIUmqPerfData *>(data), sockNum);
        header.Reset();
        header.mDataSize = totalSize;
        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send CLIControlHeader\n");
            return;
        }

        if (SocketConnHelper::SendSocketData(fd, msg.Data(), totalSize, LISTENER_SEND_RECV_TIMEOUT_MS) != totalSize) {
            UBS_VLOG_ERR("Failed to send CLIUmqPerfData\n");
            return;
        }
    }

    void ProcessTxStatRequest(int fd, CLIMessage &msg, CLIControlHeader &header)
    {
        uint32_t headerSize = sizeof(CLIDataHeader);
        uint32_t sockNum = GetSockNum(true);
        uint32_t sockDataSize = sockNum * sizeof(CLITxStatData);
        uint32_t totalSize = headerSize + sockDataSize;
        if (!msg.AllocateIfNeed(totalSize)) {
            UBS_VLOG_ERR("Failed to alloc response memory\n");
            return;
        }
        msg.ResetBuf();
        CLIDataHeader CLIheader{};
        CLIheader.socketNum = sockNum;
        memcpy(msg.Data(), &CLIheader, headerSize);

        uint8_t *data = reinterpret_cast<uint8_t *>(msg.Data()) + sizeof(CLIDataHeader);
        GetAllTxStatData(reinterpret_cast<CLITxStatData *>(data), sockNum);
        header.Reset();
        header.mDataSize = totalSize;
        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send CLIControlHeader\n");
            return;
        }
        if (SocketConnHelper::SendSocketData(fd, msg.Data(), totalSize, LISTENER_SEND_RECV_TIMEOUT_MS) != totalSize) {
            UBS_VLOG_ERR("Failed to send CLITxStatData\n");
            return;
        }
    }

    void ProcessRxStatRequest(int fd, CLIMessage &msg, CLIControlHeader &header)
    {
        uint32_t headerSize = sizeof(CLIDataHeader);
        uint32_t sockNum = GetSockNum(true);
        uint32_t sockDataSize = sockNum * sizeof(CLIRxStatData);
        uint32_t totalSize = headerSize + sockDataSize;
        if (!msg.AllocateIfNeed(totalSize)) {
            UBS_VLOG_ERR("Failed to alloc response memory\n");
            return;
        }
        msg.ResetBuf();
        CLIDataHeader CLIheader{};
        CLIheader.socketNum = sockNum;
        memcpy(msg.Data(), &CLIheader, headerSize);

        uint8_t *data = reinterpret_cast<uint8_t *>(msg.Data()) + sizeof(CLIDataHeader);
        GetAllRxStatData(reinterpret_cast<CLIRxStatData *>(data), sockNum);
        header.Reset();
        header.mDataSize = totalSize;
        if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to send CLIControlHeader\n");
            return;
        }
        if (SocketConnHelper::SendSocketData(fd, msg.Data(), totalSize, LISTENER_SEND_RECV_TIMEOUT_MS) != totalSize) {
            UBS_VLOG_ERR("Failed to send CLIRxStatData\n");
            return;
        }
    }

    uint64_t GetFirstUmqHandle()
    {
        auto mainUmq =
            umq::UmqEidTable::Instance().GetFirst(umq::UmqSetting::UMQ_LOCAL_EID, umq::UmqSetting::UMQ_UB_TRANS_MODE);
        if (mainUmq != nullptr) {
            uint64_t handle = mainUmq->GetUmqHandle();
            UBS_VLOG_DEBUG("[GetFirstUmqHandle] got handle from UmqEidTable: %llu", (unsigned long long)handle);
            return handle;
        }

        uint64_t result = UMQ_INVALID_HANDLE;
        ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
            if (result != UMQ_INVALID_HANDLE) {
                return;
            }
            if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP) {
                return;
            }
            SocketPtr socketPtr(sock);
            uint64_t umqh = GetMainUmqHandleFromSocket(socketPtr);
            if (umqh != UMQ_INVALID_HANDLE) {
                result = umqh;
            }
        });
        return result;
    }

    uint64_t GetMainUmqHandleFromSocket(SocketPtr socket)
    {
        auto *sock = socket.Get();
        if (sock == nullptr) {
            return UMQ_INVALID_HANDLE;
        }
        return static_cast<umq::UmqSocket *>(sock)->UmqHandle();
    }

    void Process(uint32_t events)
    {
        CLIMessage msg{};
        if ((events & ((uint32_t)EPOLLERR | EPOLLHUP)) != 0) {
            return;
        }

        int fd = LibcApi::accept(m_uds_fd, NULL, NULL);
        if (fd < 0) {
            UBS_VLOG_ERR("Failed to accept connection, %s\n", ock::ubs::Func::Error2Str(errno));
            return;
        }
        fd_guard tmpFd(fd);
        struct timeval tv = {};
        tv.tv_sec = UDS_SEND_RECV_TIMEOUT_S;
        if (LibcApi::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
            UBS_VLOG_ERR("Failed to set socket send timeout option\n");
            // fd_guard 会自动 close
            return;
        }

        if (LibcApi::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
            UBS_VLOG_ERR("Failed to set socket recv timeout option\n");
            // fd_guard 会自动 close
            return;
        }

        CLIControlHeader header{};
        if (SocketConnHelper::RecvSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CLIControlHeader)) {
            UBS_VLOG_ERR("Failed to recv CLIControlHeader\n");
            return;
        }

        if (header.mCmdId == CLICommand::STAT) {
            ProcessStatRequest(fd, msg, header);
        } else if (header.mCmdId == CLICommand::TOPO) {
            ProcessTopoRequest(fd, header);
        } else if (header.mCmdId == CLICommand::DELAY) {
            ProcessDelayRequest(fd, msg, header);
        } else if (header.mCmdId == CLICommand::FLOW_CONTROL) {
            ProcessFlowControlRequest(fd, msg, header);
        } else if (header.mCmdId == CLICommand::QBUF_POOL) {
            ProcessQbufPoolRequest(fd, msg, header);
        } else if (header.mCmdId == CLICommand::UMQ_INFO) {
            ProcessUmqInfoRequest(fd, msg, header);
        } else if (header.mCmdId == CLICommand::IO) {
            ProcessIoRequest(fd, msg, header);
        } else if (header.mCmdId == CLICommand::UMQ) {
            ProcessUmqRequest(fd, msg, header);
        } else if (header.mCmdId == CLICommand::PROBE) {
            if (header.mType == CLITypeParam::PROBE_OP_ENABLE) {
                ProcessProbeControl(fd, header, true);
            } else if (header.mType == CLITypeParam::PROBE_OP_DISABLE) {
                ProcessProbeControl(fd, header, false);
            } else if (header.mType == CLITypeParam::PROBE_OP_SET_DUMP_PATH) {
                ProcessProbeDumpPath(fd, header);
            } else {
                ProcessProbeRequest(fd, msg, header);
            }
        } else if (header.mCmdId == CLICommand::TX_STAT) {
            ProcessTxStatRequest(fd, msg, header);
        } else if (header.mCmdId == CLICommand::RX_STAT) {
            ProcessRxStatRequest(fd, msg, header);
        } else if (header.mCmdId == CLICommand::SPLIT_TRACE) {
            ProcessSplitTraceRequest(fd, msg, header);
        } else if (header.mCmdId == CLICommand::STAGE) {
            ProcessStageRequest(fd, msg, header);
        }
        return;
    }

    void WakeupEpoll()
    {
        uint64_t value = 1;
        ssize_t n = LibcApi::write(m_wakeup_fd, &value, sizeof(value));
        if (n != sizeof(value)) {
            UBS_VLOG_ERR("Failed to wakeup listen thread\n");
        }
    }

    void AckWakeupEpoll()
    {
        uint64_t value;
        ssize_t n = LibcApi::read(m_wakeup_fd, &value, sizeof(value));
        if (n != sizeof(value)) {
            UBS_VLOG_ERR("Failed to acknowledge wakeup listen thread\n");
        }
    }

    int GetFd()
    {
        return m_uds_fd;
    }

protected:
    int RecvCmd(int fd, CtrlHead &ipc_ctl)
    {
        if (SocketConnHelper::RecvSocketData(fd, &ipc_ctl, sizeof(CtrlHead), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CtrlHead)) {
            UBS_VLOG_ERR("Failed to recv CLIControlHeader\n");
            return -1;
        }

        if (ipc_ctl.m_data_size > CACHE_BUFFER_LEN) {
            // Currently, using 8KB of memory is more than sufficient.
            UBS_VLOG_ERR("Received data size %u exceeds cache buffer length %u\n", ipc_ctl.m_data_size,
                         CACHE_BUFFER_LEN);
            return -1;
        }

        if (ipc_ctl.m_data_size == 0) {
            return 0;
        }

        if (SocketConnHelper::RecvSocketData(fd, m_cache_buffer, ipc_ctl.m_data_size, LISTENER_SEND_RECV_TIMEOUT_MS) !=
            ipc_ctl.m_data_size) {
            UBS_VLOG_ERR("Failed to recv cache data\n");
            return -1;
        }

        return 0;
    }

    int SendCmd(int fd, CtrlHead &ipc_ctl, const char *in_data)
    {
        if (SocketConnHelper::SendSocketData(fd, &ipc_ctl, sizeof(CtrlHead), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(CtrlHead)) {
            UBS_VLOG_ERR("Failed to send CLIControlHeader\n");
            return -1;
        }

        if (ipc_ctl.m_data_size == 0) {
            return 0;
        }

        if (SocketConnHelper::SendSocketData(fd, in_data, ipc_ctl.m_data_size, LISTENER_SEND_RECV_TIMEOUT_MS) !=
            ipc_ctl.m_data_size) {
            UBS_VLOG_ERR("Failed to send cache data\n");
            return -1;
        }

        return 0;
    }

    void ProcessStats()
    {
        Statistics::Recorder::GetTitle(m_oss);
        {
            ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
                UmqSocket *umqSock = (UmqSocket *)sock;
                if (umqSock == nullptr) {
                    return;
                }
                umqSock->OutputStats(m_oss);
            });
        }
        Statistics::Recorder::FillEmptyForm(m_oss);
    }

    bool m_internal_epoll_enable = false;
    int m_uds_fd = -1;
    int m_epoll_fd = -1;
    int m_wakeup_fd = -1;
    std::ostringstream m_oss;
    uint8_t m_cache_buffer[CACHE_BUFFER_LEN]{0};
};

/* The reason for using a singleton implementation independently rather than inheriting it from the context is to 
 * avoid creating and occupying unnecessary memory when the statistic-related functionality is not enabled. */
class GlobalStatsMgr final : public Listener {
public:
    static ALWAYS_INLINE GlobalStatsMgr *GetGlobalStatsMgr(const umq_trans_mode_t trans_mode)
    {
        static GlobalStatsMgr mgr(trans_mode);
        return &mgr;
    }

    static void GlobalStatsMgrEventLoop(const umq_trans_mode_t trans_mode)
    {
        GlobalStatsMgr *mgr = GetGlobalStatsMgr(trans_mode);
        while (m_running) {
            mgr->Poll();
        }
    }

    bool ProcessEpollEvents(const epoll_event *events, const int evNum) override
    {
        // get urma perf info and update
        return Listener::ProcessEpollEvents(events, evNum) && (StatsMgr::UpdateReTxCount(m_trans_mode), true);
    }

private:
    explicit GlobalStatsMgr(umq_trans_mode_t trans_mode)
    {
        m_trans_mode = trans_mode;
        if (InternalEpollEnable() != 0) {
            throw std::runtime_error("Failed to enable internal epoll logic");
        }

        try {
            m_event_loop = new std::thread(GlobalStatsMgrEventLoop, trans_mode);
        } catch (const std::exception &e) {
            UBS_VLOG_ERR("%s\n", e.what());
            throw std::runtime_error("Failed to launch internal thread for statistics");
        }
    }

    ~GlobalStatsMgr()
    {
        m_running = false;
        if (m_event_loop != nullptr) {
            WakeupEpoll();
            m_event_loop->join();
            delete m_event_loop;
        }
    }

    std::thread *m_event_loop = nullptr;
    static volatile bool m_running;
    umq_trans_mode_t m_trans_mode;
};

/* Export StatsMgr + TxStatReporter + RxStatReporter snapshot to a single text file.
 * Called by PrintStatsMgr::ProcessStats each cycle. Format: timestamp header + three
 * statistics sections (same as CLI output, plain text, no ANSI codes).
 * File rotation: same strategy as KPI JSON (overwrite-style, 2 files max). */
void ExportStatsSnapshot(const std::string &path, uint64_t perFileThresholdMB);

/* Export QbufPoolStats (UMQ normal + tiny pool, global pool-level) snapshot to
 * ubsocket_qbuf.txt. Called by PrintStatsMgr::ExportQbufPoolStatsTick every 30s.
 * Skips the round (debug log only) when the UMQ normal pool is not initialized yet.
 * File rotation: same strategy as KPI JSON (overwrite-style, 2 files max). */
void ExportQbufPoolStats(const std::string &path, uint64_t perFileThresholdMB);

}; // namespace Statistics

#endif