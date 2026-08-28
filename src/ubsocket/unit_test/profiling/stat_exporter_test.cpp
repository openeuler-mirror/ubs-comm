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

#include "stat_exporter.h"

#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <mockcpp/mockcpp.hpp>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_set.h"
#include "core/ubsocket_core_types.h"
#include "core/umq/umq_socket.h"
#include "profiling/statistics/statistics_statsmgr.h"
#include "profiling/statistics/tx_stat_defs.h"
#include "profiling/statistics/rx_stat_defs.h"

using namespace ock::ubs;
using namespace ock::ubs::umq;

namespace {
constexpr int TEST_FD_42 = 42;
constexpr int TEST_FD_43 = 43;
constexpr int TEST_FD_44 = 44;
constexpr uint32_t TEST_PID = 1234;
constexpr time_t TEST_TS = 1700000000;
const std::string TEST_DIR = "/tmp/ubsocket/unitest/stat_exporter";

void RemoveAllFiles(const std::string &dir)
{
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

std::string MakePath(const std::string &name)
{
    return TEST_DIR + "/" + name;
}

std::vector<std::string> ListDir(const std::string &dir)
{
    std::vector<std::string> names;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) {
        return names;
    }
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        names.push_back(entry.path().filename().string());
    }
    return names;
}

std::string ReadFile(const std::string &path)
{
    std::ifstream ifs(path);
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

std::string BuildRow(int fd, const std::vector<uint32_t> &values)
{
    std::ostringstream oss;
    oss << fd;
    for (size_t i = 0; i < values.size(); ++i) {
        oss << " | " << values[i];
    }
    oss << "\n";
    return oss.str();
}

std::vector<uint32_t> MakeZeroRow(size_t count)
{
    return std::vector<uint32_t>(count, 0);
}

void SetMtime(const std::string &path, std::chrono::seconds offset)
{
    auto current = std::filesystem::last_write_time(path);
    std::filesystem::last_write_time(path, current + offset);
}
} // namespace

class StatExporterTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        GlobalSetting::UBS_TRACE_ENABLED = true;
        GlobalSetting::UBS_ENABLE_SHARE_JFR = false;
        GlobalSetting::UBS_STAT_ENABLE = true;
        RemoveAllFiles(TEST_DIR);
        std::filesystem::create_directories(TEST_DIR);
    }

    void TearDown() override
    {
        exporter_.Finalize();
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        sockets_.clear();
        errno = 0;
        RemoveAllFiles(TEST_DIR);
    }

    StatExportConfig DefaultConfig() const
    {
        StatExportConfig cfg;
        cfg.export_path = TEST_DIR;
        cfg.interval_sec = 1;
        cfg.copies = 3;
        return cfg;
    }

    UmqSocketPtr RegisterSocket(int fd, SocketCreateType createType)
    {
        UmqSocketPtr umqSock = MakeRef<UmqSocket>(fd);
        umqSock->create_type_ = createType;
        ArraySet<Socket>::GetInstance().OverrideItem(fd, umqSock.Get());
        sockets_.push_back(umqSock);
        return umqSock;
    }

    /* 装配数据面条目，使 GetUmqTxOps()/GetUmqRxOps() 返回非空（握手前为空）。
     * 必须在 GlobalSetting::UBS_STAT_ENABLE 设好之后再调用：计数器分配由
     * DataTxOps/DataRxOps 构造时的 UBS_STAT_ENABLE 决定。 */
    void WireDataPlane(const UmqSocketPtr &sock)
    {
        ASSERT_NE(sock->ReinitTxOps(), nullptr);
    }

    StatExporter exporter_;
    std::vector<UmqSocketPtr> sockets_;
};

// ==================== Init ====================

TEST_F(StatExporterTest, Instance_Singleton_ReturnsSameObject)
{
    StatExporter &first = StatExporter::Instance();
    StatExporter &second = StatExporter::Instance();
    EXPECT_EQ(&first, &second);
    EXPECT_FALSE(first.IsEnabled());
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, Init_EmptyPath_Disabled)
{
    StatExportConfig cfg = DefaultConfig();
    cfg.export_path = "";
    exporter_.Init(cfg);
    EXPECT_FALSE(exporter_.IsEnabled());
    EXPECT_FALSE(exporter_.m_enabled);
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, Init_ClampLowerBounds_ConfigClamped)
{
    StatExportConfig cfg = DefaultConfig();
    cfg.export_path = "";
    cfg.interval_sec = 0;
    cfg.copies = 0;
    exporter_.Init(cfg);
    EXPECT_EQ(exporter_.m_cfg.interval_sec, 1u);
    EXPECT_EQ(exporter_.m_cfg.copies, 1u);
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, Init_ClampUpperBounds_ConfigClamped)
{
    StatExportConfig cfg = DefaultConfig();
    cfg.interval_sec = 9999;
    cfg.copies = 100;
    exporter_.Init(cfg);
    EXPECT_TRUE(exporter_.IsEnabled());
    EXPECT_EQ(exporter_.m_cfg.interval_sec, 3600u);
    EXPECT_EQ(exporter_.m_cfg.copies, 10u);
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, Init_PathUnderRegularFile_StatFail_Disabled)
{
    const std::string blocker = MakePath("blocker");
    std::ofstream(blocker).close();
    StatExportConfig cfg = DefaultConfig();
    cfg.export_path = blocker + "/sub";
    exporter_.Init(cfg);
    EXPECT_FALSE(exporter_.IsEnabled());
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, Init_NotDirectoryRegularFile_Disabled)
{
    const std::string filePath = MakePath("afile");
    std::ofstream(filePath).close();
    StatExportConfig cfg = DefaultConfig();
    cfg.export_path = filePath;
    exporter_.Init(cfg);
    EXPECT_FALSE(exporter_.IsEnabled());
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, Init_ValidPath_Enabled)
{
    StatExportConfig cfg = DefaultConfig();
    cfg.interval_sec = 5;
    cfg.copies = 2;
    exporter_.Init(cfg);
    EXPECT_TRUE(exporter_.IsEnabled());
    EXPECT_EQ(exporter_.m_cfg.interval_sec, 5u);
    EXPECT_EQ(exporter_.m_cfg.copies, 2u);
    GlobalMockObject::verify();
}

// ==================== Finalize / ExportAll ====================

TEST_F(StatExporterTest, Finalize_Disabled_Noop)
{
    EXPECT_FALSE(exporter_.IsEnabled());
    exporter_.Finalize();
    EXPECT_FALSE(exporter_.IsEnabled());
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, Finalize_Enabled_ExportsAndDisables)
{
    exporter_.Init(DefaultConfig());
    ASSERT_TRUE(exporter_.IsEnabled());
    exporter_.Finalize();
    EXPECT_FALSE(exporter_.IsEnabled());
    EXPECT_EQ(ListDir(TEST_DIR).size(), 3u);
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, ExportAll_Disabled_Noop)
{
    exporter_.ExportAll();
    EXPECT_TRUE(ListDir(TEST_DIR).empty());
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, ExportAll_Enabled_WritesThreeFiles)
{
    RegisterSocket(TEST_FD_42, SOCK_CREATE_TYPE_CONNECT);
    exporter_.Init(DefaultConfig());
    ASSERT_TRUE(exporter_.IsEnabled());
    exporter_.ExportAll();
    bool hasStat = false;
    bool hasTx = false;
    bool hasRx = false;
    for (const auto &name : ListDir(TEST_DIR)) {
        if (name.find("_stat_") != std::string::npos) {
            hasStat = true;
        }
        if (name.find("_txstat_") != std::string::npos) {
            hasTx = true;
        }
        if (name.find("_rxstat_") != std::string::npos) {
            hasRx = true;
        }
    }
    EXPECT_TRUE(hasStat);
    EXPECT_TRUE(hasTx);
    EXPECT_TRUE(hasRx);
    GlobalMockObject::verify();
}

// ==================== ExportStatsMgr ====================

TEST_F(StatExporterTest, ExportStatsMgr_SocketOpenFail_LogsAndReturns)
{
    const std::string dirName = std::to_string(TEST_PID) + "_stat_" + std::to_string(TEST_TS) + ".txt";
    std::filesystem::create_directory(MakePath(dirName));
    exporter_.ExportStatsMgr(TEST_DIR, TEST_PID, TEST_TS);
    auto files = ListDir(TEST_DIR);
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0], dirName);
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, ExportStatsMgr_WritesCountsAndSocketRow)
{
    UmqSocketPtr umq = RegisterSocket(TEST_FD_42, SOCK_CREATE_TYPE_CONNECT);
    RegisterSocket(TEST_FD_43, SOCK_CREATE_TYPE_LISTEN);
    UmqSocketPtr tcp = RegisterSocket(TEST_FD_44, SOCK_CREATE_TYPE_CONNECT);
    tcp->type_ = SocketType::SOCK_TYPE_TCP;
    umq->GetStatsMgr()->UpdateTraceStats(Statistics::StatsMgr::RX_PACKET_COUNT, 4);
    umq->GetStatsMgr()->UpdateTraceStats(Statistics::StatsMgr::TX_PACKET_COUNT, 3);
    umq->GetStatsMgr()->UpdateTraceStats(Statistics::StatsMgr::RX_BYTE_COUNT, 6);
    umq->GetStatsMgr()->UpdateTraceStats(Statistics::StatsMgr::TX_BYTE_COUNT, 5);

    exporter_.ExportStatsMgr(TEST_DIR, TEST_PID, TEST_TS);
    const std::string content =
        ReadFile(MakePath(std::to_string(TEST_PID) + "_stat_" + std::to_string(TEST_TS) + ".txt"));
    EXPECT_NE(content.find("CLI STATISTICS MONITOR"), std::string::npos);
    EXPECT_NE(content.find("Total Sockets       : 1"), std::string::npos);
    EXPECT_NE(content.find("Connect Calls       : 0"), std::string::npos);
    EXPECT_NE(content.find("Active Conns        : 0"), std::string::npos);
    EXPECT_NE(content.find("ReTx Count          : 0"), std::string::npos);
    EXPECT_NE(content.find("42 | 4 | 3 | 6 | 5"), std::string::npos);
    EXPECT_EQ(content.find("43 |"), std::string::npos);
    EXPECT_EQ(content.find("44 |"), std::string::npos);
    GlobalMockObject::verify();
}

// ==================== ExportTxStat ====================

TEST_F(StatExporterTest, ExportTxStat_SocketOpenFail_LogsAndReturns)
{
    const std::string dirName = std::to_string(TEST_PID) + "_txstat_" + std::to_string(TEST_TS) + ".txt";
    std::filesystem::create_directory(MakePath(dirName));
    exporter_.ExportTxStat(TEST_DIR, TEST_PID, TEST_TS);
    auto files = ListDir(TEST_DIR);
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0], dirName);
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, ExportTxStat_CountersNonNull_WritesBuckets)
{
    UmqSocketPtr umq = RegisterSocket(TEST_FD_42, SOCK_CREATE_TYPE_CONNECT);
    RegisterSocket(TEST_FD_43, SOCK_CREATE_TYPE_LISTEN);
    UmqSocketPtr tcp = RegisterSocket(TEST_FD_44, SOCK_CREATE_TYPE_CONNECT);
    tcp->type_ = SocketType::SOCK_TYPE_TCP;
    WireDataPlane(umq);
    auto *txc = umq->GetUmqTxOps()->GetTxStatCounters();
    ASSERT_NE(txc, nullptr);
    txc->post_err[txstat::POST_ERR_EAGAIN_ALL] = 7;
    txc->cqe_err[txstat::CQE_ERR_RNR] = 3;

    exporter_.ExportTxStat(TEST_DIR, TEST_PID, TEST_TS);
    const std::string content =
        ReadFile(MakePath(std::to_string(TEST_PID) + "_txstat_" + std::to_string(TEST_TS) + ".txt"));
    EXPECT_NE(content.find("CLI TX STATISTICS MONITOR"), std::string::npos);
    std::vector<uint32_t> expected = MakeZeroRow(txstat::POST_ERR_MAX + txstat::CQE_ERR_MAX);
    expected[txstat::POST_ERR_EAGAIN_ALL] = 7;
    expected[txstat::POST_ERR_MAX + txstat::CQE_ERR_RNR] = 3;
    EXPECT_NE(content.find(BuildRow(TEST_FD_42, expected)), std::string::npos);
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, ExportTxStat_CountersNull_WritesZeros)
{
    GlobalSetting::UBS_STAT_ENABLE = false;
    UmqSocketPtr umq = RegisterSocket(TEST_FD_42, SOCK_CREATE_TYPE_CONNECT);
    WireDataPlane(umq);
    ASSERT_EQ(umq->GetUmqTxOps()->GetTxStatCounters(), nullptr);

    exporter_.ExportTxStat(TEST_DIR, TEST_PID, TEST_TS);
    const std::string content =
        ReadFile(MakePath(std::to_string(TEST_PID) + "_txstat_" + std::to_string(TEST_TS) + ".txt"));
    EXPECT_NE(content.find(BuildRow(TEST_FD_42, MakeZeroRow(txstat::POST_ERR_MAX + txstat::CQE_ERR_MAX))),
              std::string::npos);
    GlobalMockObject::verify();
}

// ==================== ExportRxStat ====================

TEST_F(StatExporterTest, ExportRxStat_SocketOpenFail_LogsAndReturns)
{
    const std::string dirName = std::to_string(TEST_PID) + "_rxstat_" + std::to_string(TEST_TS) + ".txt";
    std::filesystem::create_directory(MakePath(dirName));
    exporter_.ExportRxStat(TEST_DIR, TEST_PID, TEST_TS);
    auto files = ListDir(TEST_DIR);
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0], dirName);
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, ExportRxStat_CountersNonNull_WritesBuckets)
{
    UmqSocketPtr umq = RegisterSocket(TEST_FD_42, SOCK_CREATE_TYPE_CONNECT);
    RegisterSocket(TEST_FD_43, SOCK_CREATE_TYPE_LISTEN);
    UmqSocketPtr tcp = RegisterSocket(TEST_FD_44, SOCK_CREATE_TYPE_CONNECT);
    tcp->type_ = SocketType::SOCK_TYPE_TCP;
    WireDataPlane(umq);
    auto *rxc = umq->GetUmqRxOps()->GetRxStatCounters();
    ASSERT_NE(rxc, nullptr);
    rxc->poll_err[rxstat::RX_POLL_GET_EVENT_FAIL] = 5;
    rxc->cqe_err[rxstat::RXCQE_FC] = 2;
    rxc->dataset_err[rxstat::RX_DATASET_NO_BLOCK] = 1;

    exporter_.ExportRxStat(TEST_DIR, TEST_PID, TEST_TS);
    const std::string content =
        ReadFile(MakePath(std::to_string(TEST_PID) + "_rxstat_" + std::to_string(TEST_TS) + ".txt"));
    EXPECT_NE(content.find("CLI RX STATISTICS MONITOR"), std::string::npos);
    std::vector<uint32_t> expected =
        MakeZeroRow(rxstat::RX_POLL_ERR_MAX + rxstat::RXCQE_ERR_MAX + rxstat::RX_DATASET_ERR_MAX);
    expected[rxstat::RX_POLL_GET_EVENT_FAIL] = 5;
    expected[rxstat::RX_POLL_ERR_MAX + rxstat::RXCQE_FC] = 2;
    expected[rxstat::RX_POLL_ERR_MAX + rxstat::RXCQE_ERR_MAX + rxstat::RX_DATASET_NO_BLOCK] = 1;
    EXPECT_NE(content.find(BuildRow(TEST_FD_42, expected)), std::string::npos);
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, ExportRxStat_CountersNull_WritesZeros)
{
    GlobalSetting::UBS_STAT_ENABLE = false;
    UmqSocketPtr umq = RegisterSocket(TEST_FD_42, SOCK_CREATE_TYPE_CONNECT);
    WireDataPlane(umq);
    ASSERT_EQ(umq->GetUmqRxOps()->GetRxStatCounters(), nullptr);

    exporter_.ExportRxStat(TEST_DIR, TEST_PID, TEST_TS);
    const std::string content =
        ReadFile(MakePath(std::to_string(TEST_PID) + "_rxstat_" + std::to_string(TEST_TS) + ".txt"));
    EXPECT_NE(content.find(BuildRow(TEST_FD_42, MakeZeroRow(rxstat::RX_POLL_ERR_MAX + rxstat::RXCQE_ERR_MAX +
                                                              rxstat::RX_DATASET_ERR_MAX))),
              std::string::npos);
    GlobalMockObject::verify();
}

// ==================== RotateFiles ====================

TEST_F(StatExporterTest, RotateFiles_NoSuchDir_Noop)
{
    exporter_.RotateFiles(TEST_DIR + "/nonexistent", TEST_PID, 3);
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, RotateFiles_WithinCopies_NoRemoval)
{
    for (int i = 0; i < 3; ++i) {
        std::ofstream(MakePath(std::to_string(TEST_PID) + "_stat_" + std::to_string(100 + i) + ".txt")).close();
        std::ofstream(MakePath(std::to_string(TEST_PID) + "_txstat_" + std::to_string(100 + i) + ".txt")).close();
        std::ofstream(MakePath(std::to_string(TEST_PID) + "_rxstat_" + std::to_string(100 + i) + ".txt")).close();
    }
    exporter_.RotateFiles(TEST_DIR, TEST_PID, 3);
    EXPECT_EQ(ListDir(TEST_DIR).size(), 9u);
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, RotateFiles_ExceedsCopies_RemovesOldest)
{
    for (int i = 0; i < 5; ++i) {
        const std::string name = MakePath(std::to_string(TEST_PID) + "_stat_" + std::to_string(1000 + i) + ".txt");
        std::ofstream(name).close();
        SetMtime(name, std::chrono::seconds(i));
    }
    for (int i = 0; i < 4; ++i) {
        const std::string name = MakePath(std::to_string(TEST_PID) + "_txstat_" + std::to_string(1000 + i) + ".txt");
        std::ofstream(name).close();
        SetMtime(name, std::chrono::seconds(i));
    }
    const std::string rxName = MakePath(std::to_string(TEST_PID) + "_rxstat_" + std::to_string(1000) + ".txt");
    std::ofstream(rxName).close();

    exporter_.RotateFiles(TEST_DIR, TEST_PID, 3);
    auto files = ListDir(TEST_DIR);
    EXPECT_EQ(files.size(), 7u);
    for (int i = 0; i < 3; ++i) {
        EXPECT_NE(std::find(files.begin(), files.end(),
                            std::to_string(TEST_PID) + "_stat_" + std::to_string(1002 + i) + ".txt"),
                  files.end());
    }
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(std::find(files.begin(), files.end(),
                            std::to_string(TEST_PID) + "_stat_" + std::to_string(1000 + i) + ".txt"),
                  files.end());
    }
    for (int i = 1; i < 4; ++i) {
        EXPECT_NE(std::find(files.begin(), files.end(),
                            std::to_string(TEST_PID) + "_txstat_" + std::to_string(1000 + i) + ".txt"),
                  files.end());
    }
    EXPECT_EQ(std::find(files.begin(), files.end(),
                        std::to_string(TEST_PID) + "_txstat_" + std::to_string(1000) + ".txt"),
              files.end());
    EXPECT_NE(std::find(files.begin(), files.end(),
                        std::to_string(TEST_PID) + "_rxstat_" + std::to_string(1000) + ".txt"),
              files.end());
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, RotateFiles_UnrelatedFiles_Ignored)
{
    std::ofstream(MakePath("unrelated.txt")).close();
    std::ofstream(MakePath(std::to_string(TEST_PID + 1) + "_stat_1.txt")).close();
    std::ofstream(MakePath("readme")).close();
    exporter_.RotateFiles(TEST_DIR, TEST_PID, 3);
    EXPECT_EQ(ListDir(TEST_DIR).size(), 3u);
    GlobalMockObject::verify();
}

TEST_F(StatExporterTest, RotateFiles_DanglingSymlink_StatFailSkipped)
{
    const std::string linkName = MakePath(std::to_string(TEST_PID) + "_stat_dangle.txt");
    ::symlink("/nonexistent/target", linkName.c_str());
    std::ofstream(MakePath(std::to_string(TEST_PID) + "_stat_1.txt")).close();
    exporter_.RotateFiles(TEST_DIR, TEST_PID, 3);
    EXPECT_EQ(ListDir(TEST_DIR).size(), 2u);
    GlobalMockObject::verify();
}
