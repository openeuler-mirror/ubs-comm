/*
 *Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 *Description: Provide the utility for cli parse armument, etc
 *Author:
 *Create: 2026-02-09
 *Note:
 *History: 2026-02-09
*/

#ifndef CLI_ARGS_PARSER
#define CLI_ARGS_PARSER

#include <string>

#include "profiling/statistics/cli_message_header.h"

namespace ock {
namespace ubs {

class CLIArgsParser {
public:
    struct ParsedArgs {
        int pid = -1;
        CLICommand command;
        bool watch = false;
        std::string type;
    };

    static bool Parse(int argc, char *argv[], ParsedArgs &args);
};
} // namespace ubs
} // namespace ock
#endif