/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You can obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include "stat_exporter.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <ctime>
#include <fstream>
#include <sstream>
#include <vector>

#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_global_setting.h"
#include "core/ubsocket_socket_helper.h"
#include "core/umq/umq_socket.h"
#include "profiling/statistics/rx_stat_defs.h"
#include "profiling/statistics/statistics_statsmgr.h"
#include "profiling/statistics/tx_stat_defs.h"
#include "statistics.h"
#include "ubsocket_print_stats_mgr.h"

using namespace ock::ubs;
using ock::ubs::ArraySet;
using ock::ubs::SocketType;
using ock::ubs::umq::UmqSocket;

namespace ock {
namespace ubs {

static void CreateDirectory(const std::string &path)
{
    if (path.empty()) {
        return;
    }
    constexpr mode_t DEFAULT_DIR_PERMISSION = 0750;
    std::string tmpStr = path;
    for (size_t i = 1; i < tmpStr.size(); ++i) {
        if (tmpStr[i] == '/') {
            tmpStr[i] = '\0';
            mkdir(tmpStr.c_str(), DEFAULT_DIR_PERMISSION);
            tmpStr[i] = '/';
        }
    }
    mkdir(tmpStr.c_str(), DEFAULT_DIR_PERMISSION);
}

void StatExporter::Init(const StatExportConfig &cfg)
{
    m_cfg = cfg;
    if (m_cfg.interval_sec < 1) {
        m_cfg.interval_sec = 1;
    }
    if (m_cfg.interval_sec > 3600) {
        m_cfg.interval_sec = 3600;
    }
    if (m_cfg.copies < 1) {
        m_cfg.copies = 1;
    }
    if (m_cfg.copies > 10) {
        m_cfg.copies = 10;
    }
    if (m_cfg.export_path.empty()) {
        m_enabled = false;
        return;
    }
    CreateDirectory(m_cfg.export_path);
    struct stat st;
    if (stat(m_cfg.export_path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        UBS_VLOG_ERR("[StatExporter] export path not a directory: %s\n", m_cfg.export_path.c_str());
        m_enabled = false;
        return;
    }
    m_enabled = true;
    Statistics::PrintStatsMgr::GetPrintStatsMgr()->SetPeriodicExport(
        [this]() { this->ExportAll(); }, m_cfg.interval_sec);
    UBS_VLOG_INFO("[StatExporter] enabled, path=%s, interval=%u, copies=%u\n",
                  m_cfg.export_path.c_str(), m_cfg.interval_sec, m_cfg.copies);
}

void StatExporter::Finalize()
{
    if (!m_enabled) {
        return;
    }
    ExportAll();
    Statistics::PrintStatsMgr::GetPrintStatsMgr()->ClearPeriodicExport();
    m_enabled = false;
}

void StatExporter::ExportAll()
{
    if (!m_enabled) {
        return;
    }
    uint32_t pid = static_cast<uint32_t>(getpid());
    time_t ts = time(nullptr);
    ExportStatsMgr(m_cfg.export_path, pid, ts);
    ExportTxStat(m_cfg.export_path, pid, ts);
    ExportRxStat(m_cfg.export_path, pid, ts);
    RotateFiles(m_cfg.export_path, pid, m_cfg.copies);
}

static void WriteHeader(std::ofstream &ofs, const char *title)
{
    ofs << title << "\n\n";
}

void StatExporter::ExportStatsMgr(const std::string &path, uint32_t pid, time_t ts)
{
    char filename[512];
    snprintf(filename, sizeof(filename), "%s/%u_stat_%ld.txt", path.c_str(), pid, static_cast<long>(ts));
    std::ofstream ofs(filename);
    if (!ofs.is_open()) {
        UBS_VLOG_ERR("[StatExporter] failed to open %s\n", filename);
        return;
    }
    WriteHeader(ofs, "CLI STATISTICS MONITOR");
    uint32_t sockCount = 0;
    ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
        if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP ||
            sock->create_type_ == SOCK_CREATE_TYPE_LISTEN) {
            return;
        }
        sockCount++;
    });
    ofs << "Total Sockets       : " << sockCount << "\n";
    ofs << "Connect Calls       : " << Statistics::StatsMgr::GetConnCount() << "\n";
    ofs << "Active Conns        : " << Statistics::StatsMgr::GetActiveConnCount() << "\n";
    ofs << "ReTx Count          : " << Statistics::StatsMgr::GetReTxCount() << "\n";
    ofs << "\n";
    ofs << "SocketFd | Recv Packets | Send Packets | Recv Bytes | Send Bytes\n";
    ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
        if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP ||
            sock->create_type_ == SOCK_CREATE_TYPE_LISTEN) {
            return;
        }
        Statistics::CLISocketData data{};
        auto *umqSock = static_cast<UmqSocket *>(sock);
        umqSock->GetSocketCLIData(&data);
        ofs << fd << " | " << data.recvPackets << " | " << data.sendPackets << " | "
            << data.recvBytes << " | " << data.sendBytes << "\n";
    });
}

void StatExporter::ExportTxStat(const std::string &path, uint32_t pid, time_t ts)
{
    char filename[512];
    snprintf(filename, sizeof(filename), "%s/%u_txstat_%ld.txt", path.c_str(), pid, static_cast<long>(ts));
    std::ofstream ofs(filename);
    if (!ofs.is_open()) {
        UBS_VLOG_ERR("[StatExporter] failed to open %s\n", filename);
        return;
    }
    WriteHeader(ofs, "CLI TX STATISTICS MONITOR");
    using namespace txstat;
    ofs << "SocketFd | eagain_all | eagain_part | enobufs_all | enobufs_part | emlink | timeout | eflowctl | "
           "no_badqbuf | other | cqe_rnr | cqe_ack_timeout | cqe_fc | cqe_remote | cqe_local | cqe_other\n";
    ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
        if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP ||
            sock->create_type_ == SOCK_CREATE_TYPE_LISTEN) {
            return;
        }
        auto *umqSock = static_cast<UmqSocket *>(sock);
        auto *tx_ops = umqSock->GetUmqTxOps(); /* 数据面条目未装配（握手前）时为空 */
        auto *txc = (tx_ops != nullptr) ? tx_ops->GetTxStatCounters() : nullptr;
        ofs << fd;
        if (txc != nullptr) {
            for (int i = 0; i < POST_ERR_MAX; ++i) {
                ofs << " | " << txc->post_err[i];
            }
            for (int i = 0; i < CQE_ERR_MAX; ++i) {
                ofs << " | " << txc->cqe_err[i];
            }
        } else {
            for (int i = 0; i < POST_ERR_MAX + CQE_ERR_MAX; ++i) {
                ofs << " | 0";
            }
        }
        ofs << "\n";
    });
}

void StatExporter::ExportRxStat(const std::string &path, uint32_t pid, time_t ts)
{
    char filename[512];
    snprintf(filename, sizeof(filename), "%s/%u_rxstat_%ld.txt", path.c_str(), pid, static_cast<long>(ts));
    std::ofstream ofs(filename);
    if (!ofs.is_open()) {
        UBS_VLOG_ERR("[StatExporter] failed to open %s\n", filename);
        return;
    }
    WriteHeader(ofs, "CLI RX STATISTICS MONITOR");
    using namespace rxstat;
    ofs << "SocketFd | get_event_fail | poll_fail | refill_alloc_fail | refill_post_fail | qbuf_pop_fail | "
           "rxe_fc | rxe_remote | rxe_local | rxe_ack_timeout | rxe_rnr | rxe_other | "
           "dataset_no_block | flow_ctrl_failed | rearm_fail | peer_closed\n";
    ArraySet<Socket>::GetInstance().ForEach([&](int fd, Socket *sock) {
        if (sock == nullptr || sock->Type() == SocketType::SOCK_TYPE_TCP ||
            sock->create_type_ == SOCK_CREATE_TYPE_LISTEN) {
            return;
        }
        auto *umqSock = static_cast<UmqSocket *>(sock);
        auto *rx_ops = umqSock->GetUmqRxOps(); /* 数据面条目未装配（握手前）时为空 */
        auto *rxc = (rx_ops != nullptr) ? rx_ops->GetRxStatCounters() : nullptr;
        ofs << fd;
        if (rxc != nullptr) {
            for (int i = 0; i < RX_POLL_ERR_MAX; ++i) {
                ofs << " | " << rxc->poll_err[i];
            }
            for (int i = 0; i < RXCQE_ERR_MAX; ++i) {
                ofs << " | " << rxc->cqe_err[i];
            }
            for (int i = 0; i < RX_DATASET_ERR_MAX; ++i) {
                ofs << " | " << rxc->dataset_err[i];
            }
        } else {
            for (int i = 0; i < RX_POLL_ERR_MAX + RXCQE_ERR_MAX + RX_DATASET_ERR_MAX; ++i) {
                ofs << " | 0";
            }
        }
        ofs << "\n";
    });
}

void StatExporter::RotateFiles(const std::string &dir, uint32_t pid, uint32_t copies)
{
    DIR *d = opendir(dir.c_str());
    if (d == nullptr) {
        return;
    }
    struct FileEntry {
        std::string name;
        time_t mtime;
    };
    std::vector<FileEntry> statFiles;
    std::vector<FileEntry> txstatFiles;
    std::vector<FileEntry> rxstatFiles;
    char prefix[64];
    snprintf(prefix, sizeof(prefix), "%u_stat_", pid);
    char txprefix[64];
    snprintf(txprefix, sizeof(txprefix), "%u_txstat_", pid);
    char rxprefix[64];
    snprintf(rxprefix, sizeof(rxprefix), "%u_rxstat_", pid);

    struct dirent *ent;
    while ((ent = readdir(d)) != nullptr) {
        std::string name = ent->d_name;
        if (name.find(prefix) == 0 && name.find(".txt") != std::string::npos) {
            struct stat st;
            std::string full = dir + "/" + name;
            if (stat(full.c_str(), &st) == 0) {
                statFiles.push_back({full, st.st_mtime});
            }
        } else if (name.find(txprefix) == 0 && name.find(".txt") != std::string::npos) {
            struct stat st;
            std::string full = dir + "/" + name;
            if (stat(full.c_str(), &st) == 0) {
                txstatFiles.push_back({full, st.st_mtime});
            }
        } else if (name.find(rxprefix) == 0 && name.find(".txt") != std::string::npos) {
            struct stat st;
            std::string full = dir + "/" + name;
            if (stat(full.c_str(), &st) == 0) {
                rxstatFiles.push_back({full, st.st_mtime});
            }
        }
    }
    closedir(d);

    auto doRotate = [&](std::vector<FileEntry> &files) {
        if (files.size() <= copies) {
            return;
        }
        std::sort(files.begin(), files.end(),
                  [](const FileEntry &a, const FileEntry &b) { return a.mtime > b.mtime; });
        for (size_t i = copies; i < files.size(); ++i) {
            remove(files[i].name.c_str());
        }
    };
    doRotate(statFiles);
    doRotate(txstatFiles);
    doRotate(rxstatFiles);
}

}  // namespace ubs
}  // namespace ock
