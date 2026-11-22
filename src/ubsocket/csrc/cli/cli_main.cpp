/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Provide the main for cli client, etc
 * Author:
 * Create: 2026-02-09
 * Note:
 * History: 2026-02-09
*/

#include <unistd.h>
#include <cstdlib>

#include "cli_args_parser.h"
#include "cli_client.h"
#include "cli_log.h"
#include "cli_terminal_display.h"
#include "profiling/statistics/cli_message_buffer.h"
#include "under_api/dl_libc_api.h"

int main(int argc, char *argv[])
{
    ock::ubs::CLIArgsParser::ParsedArgs args;
    if (!ock::ubs::CLIArgsParser::Parse(argc, argv, args)) {
        return -1;
    }

    ock::ubs::CLIClient client("ubscli-", args.pid);
    ock::ubs::CLIMessageBuffer response{};
    ock::ubs::LibcApi::Load();
    int result = EXIT_SUCCESS;
    if (args.command == ock::ubs::CLICommand::STAT) {
        result = client.Query(args, response);
        if (result == 0 && !ock::ubs::TerminalDisplay::DisplayStat(response, args.watch)) {
            result = EXIT_FAILURE;
        }
        while (args.watch) {
            sleep(1);
            if (client.Query(args, response) == 0) {
                ock::ubs::TerminalDisplay::DisplayStat(response, args.watch);
            }
        }
    } else if (args.command == ock::ubs::CLICommand::DELAY) {
        ock::ubs::TerminalDisplay player{};
        result = client.Query(args, response);
        if (result == 0) {
            player.DisplayDelayTraceInfo(static_cast<uint8_t *>(response.Data()), response.DataLen());
        }
    } else {
        CLI_LOG("Invalid command\n");
        result = EXIT_FAILURE;
    }
    ock::ubs::LibcApi::UnLoad();

    return result == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
