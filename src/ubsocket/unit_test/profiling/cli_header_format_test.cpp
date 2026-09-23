/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * Description: UT for CLI display format vs file dump format consistency
 * Create: 2026-09-22
 */

#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>
#include <cstring>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include "cli_terminal_display.h"
#include "profiling/statistics/cli_message.h"

using namespace Statistics;

namespace {

class StdoutCapture {
public:
    explicit StdoutCapture(const std::string &tmpPath)
        : m_tmpPath(tmpPath), m_oldFd(dup(STDOUT_FILENO)) {
        int fd = open(m_tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        dup2(fd, STDOUT_FILENO);
        close(fd);
    }
    ~StdoutCapture() {
        fflush(stdout);
        dup2(m_oldFd, STDOUT_FILENO);
        close(m_oldFd);
    }
    std::string GetOutput() {
        fflush(stdout);
        std::ifstream f(m_tmpPath);
        return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    }

private:
    std::string m_tmpPath;
    int m_oldFd;
};

std::string StripAnsi(const std::string &s) {
    static const std::regex ansi("\033\\[[0-9;]*[a-zA-Z]");
    return std::regex_replace(s, ansi, "");
}

std::string TrimRight(const std::string &s) {
    size_t end = s.find_last_not_of(" \t\r\n");
    if (end == std::string::npos) {
        return "";
    }
    return s.substr(0, end + 1);
}

/* Extract a block of text from the output, starting at the line containing
 * startMarker and ending at (and including) the line containing endMarker.
 * ANSI codes are stripped, each line is right-trimmed, empty lines between
 * start and end are preserved. */
std::string ExtractBlock(const std::string &output, const std::string &startMarker,
                         const std::string &endMarker) {
    std::stringstream ss(output);
    std::string line;
    std::string result;
    bool inBlock = false;
    while (std::getline(ss, line)) {
        std::string clean = TrimRight(line);
        if (!inBlock) {
            if (clean.find(startMarker) != std::string::npos) {
                inBlock = true;
                result = clean;
                if (clean.find(endMarker) != std::string::npos) {
                    return result;
                }
                continue;
            }
        } else {
            result += "\n" + clean;
            if (clean.find(endMarker) != std::string::npos) {
                return result;
            }
        }
    }
    return result;
}

/* Build the expected stat block from a CLIDataHeader, matching the file format
 * (ExportStatsSnapshot in statistics.cpp). The value fields use the same
 * formatting as the file dump so the overall string can be compared directly. */
std::string BuildExpectedStatBlock(const CLIDataHeader &h) {
    std::ostringstream oss;
    oss << "CLI STATISTICS MONITOR";
    oss << "\nTotal Sockets       : " << h.socketNum;
    oss << "\nConnect Calls       : " << h.connNum;
    oss << "\nActive Conns        : " << h.activeConn;
    oss << "\nReTx Count          : " << h.reTxCount;
    oss << "\nPool Total Capacity : " << h.poolTotalNum;
    oss << "\nPool Available Count: " << h.poolAvailableNum;
    oss << "\nPool In Use Count   : " << h.poolInUseNum;
    oss << "\n";
    oss << "\n SocketFd | Creation Time       | Remote Ip         | Local Eid                               "
           "| Remote Eid                              | Recv Packets | Send Packets | Recv Bytes | "
           "Send Bytes | Error Packets | Lost Packets | Bigdata CtrlRcv | Bigdata Read | Bigdata CtrlSnd";
    return oss.str();
}

std::string BuildExpectedTxStatBlock() {
    std::ostringstream oss;
    oss << "CLI TX STATISTICS MONITOR";
    oss << "\n";
    oss << "\n SocketFd | eagain_all   | eagain_part   | enobufs_all  | enobufs_part   | emlink  | "
           "timeout  | eflowctl  | no_badqbuf  | other  | cqe_rnr  | cqe_ack_timeout  | cqe_fc  | "
           "cqe_remote | cqe_local | cqe_other";
    return oss.str();
}

std::string BuildExpectedRxStatBlock() {
    std::ostringstream oss;
    oss << "CLI RX STATISTICS MONITOR";
    oss << "\n";
    /* Note: last column "peer_closed" — file format pads to width 12 (trailing space),
     * but ExtractBlock applies TrimRight per line, so we match without trailing space. */
    oss << "\n SocketFd | get_event_fail  | poll_fail   | refill_alloc_fail  | refill_post_fail   "
           "| qbuf_pop_fail | rxe_fc  | rxe_remote  | rxe_local  | rxe_ack_timeout | rxe_rnr  | "
           "rxe_other  | dataset_no_block | flow_ctrl_failed  | rearm_fail  | peer_closed";
    return oss.str();
}

} // namespace

TEST(CliHeaderFormatTest, StatHeaderMatchesFileFormat) {
    CLIDataHeader header{};
    header.socketNum = 0;
    header.connNum = 1;
    header.activeConn = 0;
    header.reTxCount = 0;
    header.poolTotalNum = 800;
    header.poolAvailableNum = 800;
    header.poolInUseNum = 0;
    uint32_t dataLen = sizeof(CLIDataHeader);
    std::vector<uint8_t> data(dataLen, 0);
    memcpy(data.data(), &header, dataLen);

    TerminalDisplay display;
    std::string output;
    {
        StdoutCapture cap("/tmp/ubstat_hdr_test_stat.txt");
        display.DisplaySocketInfo(data.data(), dataLen);
        output = cap.GetOutput();
    }

    std::string clean = StripAnsi(output);

    /* Extract the CLI block from "CLI STATISTICS MONITOR" to the SocketFd header line */
    std::string cliBlock = ExtractBlock(clean, "CLI STATISTICS MONITOR", "Bigdata CtrlSnd");
    ASSERT_FALSE(cliBlock.empty()) << "Stat block not found in CLI output";

    /* Build expected block from the same header data — direct whole-string comparison */
    std::string expected = BuildExpectedStatBlock(header);
    EXPECT_EQ(cliBlock, expected) << "CLI stat block does not match file format";
}

TEST(CliHeaderFormatTest, TxStatHeaderMatchesFileFormat) {
    CLIDataHeader header{};
    header.socketNum = 0;
    uint32_t dataLen = sizeof(CLIDataHeader);
    std::vector<uint8_t> data(dataLen, 0);
    memcpy(data.data(), &header, dataLen);

    TerminalDisplay display;
    std::string output;
    {
        StdoutCapture cap("/tmp/ubstat_hdr_test_txstat.txt");
        display.DisplayTxStatInfo(data.data(), dataLen);
        output = cap.GetOutput();
    }

    std::string clean = StripAnsi(output);

    /* Extract the CLI block from "CLI TX STATISTICS MONITOR" to the header line */
    std::string cliBlock = ExtractBlock(clean, "CLI TX STATISTICS MONITOR", "cqe_other");
    ASSERT_FALSE(cliBlock.empty()) << "TxStat block not found in CLI output";

    std::string expected = BuildExpectedTxStatBlock();
    EXPECT_EQ(cliBlock, expected) << "CLI txstat block does not match file format";
}

TEST(CliHeaderFormatTest, RxStatHeaderMatchesFileFormat) {
    CLIDataHeader header{};
    header.socketNum = 0;
    uint32_t dataLen = sizeof(CLIDataHeader);
    std::vector<uint8_t> data(dataLen, 0);
    memcpy(data.data(), &header, dataLen);

    TerminalDisplay display;
    std::string output;
    {
        StdoutCapture cap("/tmp/ubstat_hdr_test_rxstat.txt");
        display.DisplayRxStatInfo(data.data(), dataLen);
        output = cap.GetOutput();
    }

    std::string clean = StripAnsi(output);

    /* Extract the CLI block from "CLI RX STATISTICS MONITOR" to the header line */
    std::string cliBlock = ExtractBlock(clean, "CLI RX STATISTICS MONITOR", "peer_closed");
    ASSERT_FALSE(cliBlock.empty()) << "RxStat block not found in CLI output";

    std::string expected = BuildExpectedRxStatBlock();
    EXPECT_EQ(cliBlock, expected) << "CLI rxstat block does not match file format";
}
