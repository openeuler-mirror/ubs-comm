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
        if (watch && interactive && printf("%s%s", CLEAR_SCREEN, CURSOR_HOME) < 0) {
            return false;
        }
        return fwrite(text.data(), 1, text.size(), stdout) == text.size() && fflush(stdout) == 0;
    } catch (...) {
        CLI_LOG("Failed to format stat snapshot. State: response size=%u bytes. "
                "Impact: the snapshot was not displayed. Action: retry stat and check available memory if it recurs.\n",
                message.DataLen());
        return false;
    }
}

void TerminalDisplay::DisplayDelayTraceInfo(uint8_t *data, uint32_t dataLen)
{
    if (data == nullptr) {
        CLI_LOG("Invalid data, data is null\n");
        return;
    }
    uint32_t headerSize = sizeof(CLIDelayHeader);
    if (dataLen < headerSize) {
        CLI_LOG("Invalid data size\n");
        return;
    }
    CLIDelayHeader header{};
    memcpy(&header, data, headerSize);

    if (header.retCode != 0) {
        printf("Error occur while deal delay operation\n");
        return;
    }
    if (header.tracePointDataSize != dataLen - headerSize) {
        CLI_LOG("Invalid data size\n");
        return;
    }

    if (dataLen == headerSize) {
        PrintProfValue();
        return;
    }

    std::string recvDataStr(static_cast<const char *>(static_cast<const void *>(data + headerSize)),
                            header.tracePointDataSize);
    PrintProfData(recvDataStr);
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

void TerminalDisplay::PrintProfData(std::string &outputData)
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
    printf("%s", oss.str().c_str());
}

void TerminalDisplay::PrintProfValue()
{
    std::ostringstream oss;
    oss << "Success to deal delay operation. \n";
    printf("%s", oss.str().c_str());
}
} // namespace ubs
} // namespace ock
