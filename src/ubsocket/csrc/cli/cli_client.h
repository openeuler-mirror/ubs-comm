/*
 *Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 *Description: Provide the utility for cli client, etc
 *Author:
 *Create: 2026-02-09
 *Note:
 *History: 2026-02-09
*/

#ifndef CLI_CLIENT
#define CLI_CLIENT

#include <cstddef>
#include <cstdint>
#include <string>

#include "cli_args_parser.h"

namespace ock {
namespace ubs {

class CLIMessageBuffer;

class CLIClient {
public:
    static constexpr size_t MAX_RESPONSE_SIZE = CLI_MAX_RESPONSE_SIZE;
    static constexpr uint32_t CLI_CLIENT_IO_TIMEOUT_MS = 200;

    explicit CLIClient(std::string serverPath, int pid);

    ~CLIClient() = default;

    int Query(CLIArgsParser::ParsedArgs &args, CLIMessageBuffer &response);

private:
    int SetSocketTimeout(int sockFd) const;

    int QueryStat(int sockFd, CLIMessageBuffer &response);
    int QueryIobuf(int sockFd, CLIMessageBuffer &response);

    int ProcessDelayQuery(int sockFd, CLIMessageBuffer &response, CLIArgsParser::ParsedArgs &args);

    uint32_t target_pid_;
    std::string server_path_;
};
} // namespace ubs
} // namespace ock
#endif
