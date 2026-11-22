/*
 *Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 *Description: Provide the utility for cli parse armument, etc
 *Author:
 *Create: 2026-02-09
 *Note:
 *History: 2026-02-09
*/

#include "cli_args_parser.h"

#include <getopt.h>
#include <cerrno>
#include <cstdint>
#include <cstdlib>

#include "cli_log.h"

namespace ock {
namespace ubs {

namespace {
constexpr option OPTIONS[] = {
    {"pid", required_argument, nullptr, 'p'},
    {"help", no_argument, nullptr, 'h'},
    {"watch", no_argument, nullptr, 'w'},
    {"type", required_argument, nullptr, 't'},
    {nullptr, 0, nullptr, 0},
};

void PrintUsage(const char *progName)
{
    printf("=============================================\n");
    printf("Usage: %s <command> [options]\n", progName);
    printf("=============================================\n");
    printf("Commands:\n");
    printf("  stat      Query detailed information of each socket in the specified process\n");
    printf("  iobuf     Query the I/O buffer pool DFX dump in the specified process\n");
    printf("  delay     Show or operate trace point delay in the specified process\n");
    printf("\n");
    printf("Global Options (applicable to all commands):\n");
    printf("  -p, --pid <pid>        Required, specify the process ID to query (Range: 0~%d)\n", INT32_MAX);
    printf("  -h, --help             Show this help message and exit\n");
    printf("\n");
    printf("Command-specific Options:\n");
    printf("  [stat and iobuf commands]:\n");
    printf("    -w, --watch          Optional, enable real-time monitoring (refresh info every second)\n");
    printf("\n");
    printf("  [delay command only]:\n");
    printf("    -t, --type <op_type>   Required, specify operation you want (must in query, enable, reset)\n");
    printf("\n");
    printf("Examples:\n");
    printf("  1. Query socket info of process 1234:\n");
    printf("     %s stat -p 1234\n", progName);
    printf("  2. Real-time monitor socket info of process 1234 (refresh every second):\n");
    printf("     %s stat -p 1234 -w\n", progName);
    printf("  3. Query the I/O buffer pool of process 1234:\n");
    printf("     %s iobuf -p 1234\n", progName);
    printf("  4. Show the delay time of trace point delay in the specified process:\n");
    printf("     %s delay -p 1234 -t query\n", progName);
    printf("  5. Change the switch status of trace:\n");
    printf("     %s delay -p 1234 -t enable\n", progName);
    printf("=============================================\n");
}

CLICommand ParseCommand(const std::string &cmd)
{
    if (cmd == "stat") {
        return CLICommand::STAT;
    }
    if (cmd == "iobuf") {
        return CLICommand::IOBUF;
    }
    if (cmd == "delay") {
        return CLICommand::DELAY;
    }
    return CLICommand::INVALID;
}
} // namespace

bool CLIArgsParser::Parse(int argc, char *argv[], ParsedArgs &args)
{
    optind = 0;
    int opt;
    while ((opt = getopt_long(argc, argv, "hwp:t:", OPTIONS, nullptr)) != -1) {
        switch (opt) {
            case 'p': {
                char *endPtr = nullptr;
                errno = 0;
                long pid = strtol(optarg, &endPtr, 10);
                if (errno != 0 || endPtr == optarg || *endPtr != '\0' || pid < 0 || pid > INT32_MAX) {
                    CLI_LOG("Invalid pid %s\n", optarg);
                    return false;
                }
                args.pid = static_cast<int>(pid);
                break;
            }
            case 'w':
                args.watch = true;
                break;
            case 't':
                args.type = optarg;
                break;
            case 'h':
            default:
                PrintUsage(argv[0]);
                return false;
        }
    }
    if (optind >= argc) {
        CLI_LOG("Missing command (e.g., 'stat', 'iobuf', 'delay')\n");
        PrintUsage(argv[0]);
        return false;
    }

    args.command = ParseCommand(argv[optind]);
    if (args.command == CLICommand::INVALID) {
        CLI_LOG("Invalid command (e.g., 'stat', 'iobuf', 'delay')\n");
        return false;
    }
    if (args.pid < 0) {
        std::fprintf(stderr, "%s requires -p <pid>\n", argv[optind]);
        return false;
    }
    return true;
}

} // namespace ubs
} // namespace ock
