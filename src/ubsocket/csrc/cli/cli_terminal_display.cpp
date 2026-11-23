/*
 *Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 *Description: Provide the utility for cli client display data, etc
 *Author:
 *Create: 2026-02-09
 *Note:
 *History: 2026-02-09
*/
#include "cli_terminal_display.h"

#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <vector>

#include "cli_log.h"
#include "profiling/statistics/cli_message_buffer.h"
#include "profiling/statistics/cli_message_header.h"
#include "profiling/statistics/stat_format.h"

namespace ock {
namespace ubs {

namespace {
constexpr int COL_WIDTH_MIN = 20;
constexpr int COL_WIDTH_MAX = 30;
constexpr int PROF_VALUE_SUM = 7;

std::vector<std::string> Split(const std::string &s, char delimiter)
{
    std::vector<std::string> tokens;
    std::string token;
    std::istringstream tokenStream(s);
    while (std::getline(tokenStream, token, delimiter)) {
        tokens.push_back(token);
    }
    return tokens;
}
} // namespace

bool TerminalDisplay::DisplayStat(const CLIMessageBuffer &message, bool watch)
{
    try {
        const bool interactive = isatty(STDOUT_FILENO) == 1;
        const auto text = FormatStat(message, interactive);
        return WriteSnapshot(text.data(), text.size(), watch && interactive);
    } catch (...) {
        CLI_LOG("Failed to format stat snapshot. State: response size=%u bytes. "
                "Impact: the snapshot was not displayed. Action: retry stat and check available memory if it recurs.\n",
                message.DataLen());
        return false;
    }
}

bool TerminalDisplay::DisplayIobuf(const CLIMessageBuffer &message, bool watch)
{
    return WriteSnapshot(message.Data(), message.DataLen(), watch && isatty(STDOUT_FILENO) == 1);
}

bool TerminalDisplay::WriteSnapshot(const void *data, size_t size, bool clear)
{
    if ((clear && std::printf("%s%s", CLEAR_SCREEN, CURSOR_HOME) < 0) || std::fwrite(data, 1, size, stdout) != size ||
        std::fflush(stdout) != 0) {
        CLI_LOG("Failed to write the response to stdout.\n");
        return false;
    }
    return true;
}

bool TerminalDisplay::DisplayDelayTraceInfo(const CLIMessageBuffer &message)
{
    const auto *data = static_cast<const char *>(message.Data());
    const auto dataLen = message.DataLen();
    if (data == nullptr) {
        CLI_LOG("Invalid data, data is null\n");
        return false;
    }
    uint32_t headerSize = sizeof(CLIDelayHeader);
    if (dataLen < headerSize) {
        CLI_LOG("Invalid data size\n");
        return false;
    }
    CLIDelayHeader header{};
    memcpy(&header, data, headerSize);

    if (header.retCode != 0) {
        CLI_LOG("Delay operation failed. Response code: %d\n", header.retCode);
        return false;
    }
    if (header.tracePointDataSize != dataLen - headerSize) {
        CLI_LOG("Invalid data size\n");
        return false;
    }

    if (dataLen == headerSize) {
        constexpr char success[] = "Success to deal delay operation. \n";
        return WriteSnapshot(success, sizeof(success) - 1, false);
    }

    return PrintProfData(std::string(data + headerSize, header.tracePointDataSize));
}

void TerminalDisplay::PrintProfTitle(std::ostringstream &oss)
{
    constexpr int timeBufSize = 32;
    time_t now = time(nullptr);
    char timeBuf[timeBufSize];
    struct tm timeInfo;
    if (localtime_r(&now, &timeInfo) != nullptr) {
        std::strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%d %H:%M:%S", &timeInfo);
    } else {
        timeBuf[0] = '\0';
        CLI_LOG("Failed to create timeStamp.\n");
    }
    oss << "timeStamp: " << timeBuf << "\n";
    oss << std::left << std::setw(COL_WIDTH_MAX) << "[TRACE_NAME]" << std::setw(COL_WIDTH_MIN) << "SUCCESS"
        << std::setw(COL_WIDTH_MIN) << "FAILURE" << std::setw(COL_WIDTH_MIN) << "TOTAL(ns)" << std::setw(COL_WIDTH_MIN)
        << "AVG(ns)" << std::setw(COL_WIDTH_MIN) << "MAX(ns)" << std::setw(COL_WIDTH_MIN) << "MIN(ns)" << "\n";
}

bool TerminalDisplay::PrintProfData(const std::string &outputData)
{
    std::ostringstream oss;
    PrintProfTitle(oss);

    auto tp_items = Split(outputData, ';');
    for (const auto &item : tp_items) {
        if (item.empty()) {
            continue;
        }
        auto fields = Split(item, ',');
        if (fields.size() != PROF_VALUE_SUM) {
            continue;
        }
        oss << std::left;
        for (size_t i = 0; i < fields.size(); ++i) {
            if (!i) {
                oss << std::setw(COL_WIDTH_MAX);
            } else {
                oss << std::setw(COL_WIDTH_MIN);
            }
            oss << fields[i];
        }
        oss << "\n";
    }
    oss << "Success to deal delay operation. \n";
    const auto text = oss.str();
    return WriteSnapshot(text.data(), text.size(), false);
}
} // namespace ubs
} // namespace ock
