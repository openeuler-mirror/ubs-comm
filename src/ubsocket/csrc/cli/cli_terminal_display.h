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

#include <cstdint>
#include <cstdio>
#include <iosfwd>
#include <string>

namespace ock {
namespace ubs {

class CLIMessageBuffer;

class TerminalDisplay {
    static constexpr const char *CURSOR_HOME = "\033[H";
    static constexpr const char *CLEAR_SCREEN = "\033[2J";
    static constexpr const char *COLOR_RESET = "\033[0m";

public:
    ~TerminalDisplay()
    {
        printf("%s\n", COLOR_RESET);
    }
    static bool DisplayStat(const CLIMessageBuffer &message, bool watch);
    void DisplayDelayTraceInfo(uint8_t *data, uint32_t dataLen);

private:
    void PrintProfTitle(std::ostringstream &oss);
    void PrintProfData(std::string &outputData);
    void PrintProfValue();
};
} // namespace ubs
} // namespace ock
#endif
