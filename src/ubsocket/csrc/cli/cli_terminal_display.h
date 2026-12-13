/*
 *Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 *Description: Provide the utility for cli client display data, etc
 *Author:
 *Create: 2026-02-09
 *Note:
 *History: 2026-02-09
*/

#ifndef CLI_TERMINAL_DISPLAY
#define CLI_TERMINAL_DISPLAY

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <string>

namespace ock {
namespace ubs {

class CLIMessageBuffer;

class TerminalDisplay {
    static constexpr const char *CURSOR_HOME = "\033[H";
    static constexpr const char *CLEAR_SCREEN = "\033[2J";

public:
    static bool DisplayStat(const CLIMessageBuffer &message, bool watch);
    static bool DisplayIobuf(const CLIMessageBuffer &message, bool watch);
    static bool DisplayDelayTraceInfo(const CLIMessageBuffer &message);

private:
    static bool WriteSnapshot(const void *data, size_t size, bool clear);
    static void PrintProfTitle(std::ostringstream &oss);
    static bool PrintProfData(const std::string &outputData);
};
} // namespace ubs
} // namespace ock
#endif
