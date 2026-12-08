/*
 *Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 *Description: Provide the utility for cli client, etc
 *Author:
 *Create: 2026-02-09
 *Note:
 *History: 2026-02-09
*/

#include "cli_client.h"

#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <cstddef>
#include <cstring>
#include <unordered_map>

#include "cli_log.h"
#include "common/ubsocket_common_includes.h"
#include "core/ubsocket_socket_helper.h"
#include "profiling/statistics/cli_message_buffer.h"
#include "profiling/statistics/cli_message_header.h"
#include "profiling/statistics/stat_data.h"
#include "under_api/dl_libc_api.h"

namespace ock {
namespace ubs {

CLIClient::CLIClient(std::string serverPath, int pid)
    : target_pid_(static_cast<uint32_t>(pid)),
      server_path_(serverPath + std::to_string(pid))
{
}

int CLIClient::QueryStat(int sockFd, CLIMessageBuffer &response)
{
    CLIControlHeader header{};
    header.cmd_id = CLICommand::STAT;
    if (SocketConnHelper::SendSocketData(sockFd, &header, sizeof(CLIControlHeader), CLI_CLIENT_IO_TIMEOUT_MS) !=
        sizeof(CLIControlHeader)) {
        CLI_LOG("Failed to send stat request. State: pid=%u, fd=%d, errno=%d. "
                "Impact: no snapshot was received. Action: confirm the target process is running and retry stat.\n",
                target_pid_, sockFd, errno);
        return -1;
    }
    if (SocketConnHelper::RecvSocketData(sockFd, &header, sizeof(CLIControlHeader), CLI_CLIENT_IO_TIMEOUT_MS) !=
        sizeof(CLIControlHeader)) {
        CLI_LOG("Failed to receive stat response header. State: pid=%u, fd=%d, errno=%d. "
                "Impact: no snapshot was received. Action: check the target process logs and retry stat.\n",
                target_pid_, sockFd, errno);
        return -1;
    }
    if (header.cmd_id != CLICommand::STAT) {
        CLI_LOG("Unexpected stat response header. State: pid=%u, command=%u. "
                "Action: check that ubstat and the target use the same CLI protocol.\n",
                target_pid_, static_cast<unsigned>(header.cmd_id));
        return -1;
    }
    if (header.error_code != CLIErrorCode::OK) {
        CLI_LOG("Target process rejected the stat request. State: pid=%u, response code=%u. "
                "Impact: no snapshot was returned. Action: check the target process logs.\n",
                target_pid_, static_cast<unsigned>(header.error_code));
        return -1;
    }
    uint32_t payloadLen = header.data_size;
    if (payloadLen < sizeof(StatDataHeader) || payloadLen > MAX_RESPONSE_SIZE) {
        CLI_LOG("Stat response length is out of bounds. State: pid=%u, declared=%u, allowed=%zu..%zu bytes. "
                "Impact: the response was discarded. Action: verify stat protocol compatibility with the target.\n",
                target_pid_, payloadLen, sizeof(StatDataHeader), MAX_RESPONSE_SIZE);
        return -1;
    }

    if (!response.AllocateIfNeed(payloadLen)) {
        CLI_LOG("Failed to allocate stat response buffer. State: pid=%u, requested=%u bytes. "
                "Impact: the snapshot could not be read. Action: check available memory and retry stat.\n",
                target_pid_, payloadLen);
        return -1;
    }

    if (SocketConnHelper::RecvSocketData(sockFd, response.Data(), payloadLen, CLI_CLIENT_IO_TIMEOUT_MS) != payloadLen) {
        CLI_LOG("Failed to receive stat payload. State: pid=%u, expected=%u bytes, errno=%d. "
                "Impact: no complete snapshot is available. Action: check the target process logs and retry stat.\n",
                target_pid_, payloadLen, errno);
        return -1;
    }
    const auto *data = static_cast<const StatDataHeader *>(response.Data());
    uint32_t textOffset = 0;
    uint32_t textSize = 0;
    if (!StatPayloadValid(*data, response.Data(), payloadLen, textOffset, textSize)) {
        const uint64_t expectedLen = sizeof(StatDataHeader) + uint64_t{data->socket_num} * sizeof(StatDataEntry);
        CLI_LOG("Stat payload failed validation. State: expected>=%llu, received=%u bytes. "
                "Impact: the snapshot was discarded. "
                "Action: verify that ubstat and the target UBSocket build support the same stat protocol.\n",
                static_cast<unsigned long long>(expectedLen), payloadLen);
        return -1;
    }
    if (data->pid != target_pid_) {
        CLI_LOG("Stat response PID mismatch. State: requested pid=%u, response pid=%u. "
                "Impact: the snapshot was discarded. Action: confirm the target PID and retry stat.\n",
                target_pid_, data->pid);
        return -1;
    }
    // Validate the role byte before the formatter reads it as a bool.
    const auto *entry = static_cast<const unsigned char *>(response.Data()) + sizeof(StatDataHeader);
    for (uint32_t index = 0; index < data->socket_num; ++index) {
        if (entry[offsetof(StatDataEntry, is_client)] > 1) {
            CLI_LOG("Invalid client flag in stat payload. State: pid=%u, entry=%u. "
                    "Impact: the snapshot was discarded. Action: check the target UBSocket build.\n",
                    target_pid_, index);
            return -1;
        }
        entry += sizeof(StatDataEntry);
    }
    response.SetDataLen(payloadLen);
    return 0;
}

int CLIClient::QueryIobuf(int sockFd, CLIMessageBuffer &response)
{
    CLIControlHeader header{};
    header.cmd_id = CLICommand::IOBUF;
    if (SocketConnHelper::SendSocketData(sockFd, &header, sizeof(header), CLI_CLIENT_IO_TIMEOUT_MS) != sizeof(header)) {
        CLI_LOG("Failed to send iobuf request for pid %u: %s\n", target_pid_, Func::Error2Str(errno));
        return -1;
    }
    if (SocketConnHelper::RecvSocketData(sockFd, &header, sizeof(header), CLI_CLIENT_IO_TIMEOUT_MS) != sizeof(header)) {
        CLI_LOG("Failed to receive iobuf response for pid %u. Check that the target supports iobuf.\n", target_pid_);
        return -1;
    }
    const uint32_t size = header.data_size;
    if (header.cmd_id != CLICommand::IOBUF || size == 0 || size > MAX_RESPONSE_SIZE) {
        CLI_LOG("Invalid iobuf response header for pid %u.\n", target_pid_);
        return -1;
    }
    if (!response.AllocateIfNeed(size) ||
        SocketConnHelper::RecvSocketData(sockFd, response.Data(), size, CLI_CLIENT_IO_TIMEOUT_MS) != size) {
        CLI_LOG("Could not read a complete iobuf response for pid %u.\n", target_pid_);
        return -1;
    }
    if (header.error_code != CLIErrorCode::OK) {
        CLI_LOG("iobuf query failed for pid %u: %.*s\n", target_pid_, static_cast<int>(size),
                static_cast<const char *>(response.Data()));
        return -1;
    }
    response.SetDataLen(size);
    return 0;
}

static std::unordered_map<std::string, CLITypeParam> delayTypeNameToType = {
    {"query", CLITypeParam::TRACE_OP_QUERY},
    {"enable", CLITypeParam::TRACE_OP_ENABLE_TRACE},
    {"reset", CLITypeParam::TRACE_OP_RESET},
};

CLITypeParam tranCliTypeParam(const std::string &name, CLITypeParam *type,
                              const std::unordered_map<std::string, CLITypeParam> &nameToType)
{
    auto it = nameToType.find(name);
    if (it != nameToType.end()) {
        *type = it->second;
        return it->second;
    }
    return CLITypeParam::INVALID;
}

int CLIClient::ProcessDelayQuery(int sockFd, CLIMessageBuffer &response, CLIArgsParser::ParsedArgs &args)
{
    CLIControlHeader header{};
    header.cmd_id = CLICommand::DELAY;
    if (tranCliTypeParam(args.type, &header.type, delayTypeNameToType) == CLITypeParam::INVALID) {
        CLI_LOG("Invalid type param for delay\n");
        return -1;
    }

    if (SocketConnHelper::SendSocketData(sockFd, &header, sizeof(CLIControlHeader), CLI_CLIENT_IO_TIMEOUT_MS) !=
        sizeof(CLIControlHeader)) {
        CLI_LOG("Failed to send CLIControlHeader\n");
        return -1;
    }
    if (SocketConnHelper::RecvSocketData(sockFd, &header, sizeof(CLIControlHeader), CLI_CLIENT_IO_TIMEOUT_MS) !=
        sizeof(CLIControlHeader)) {
        CLI_LOG("Failed to recv CLIControlHeader\n");
        return -1;
    }
    uint32_t payloadLen = header.data_size;
    if (payloadLen == 0 || payloadLen > MAX_RESPONSE_SIZE) {
        CLI_LOG("Invalid paylaod size: %d\n", payloadLen);
        return -1;
    }

    if (!response.AllocateIfNeed(payloadLen)) {
        CLI_LOG("Failed to alloc reponsese memory\n");
        return -1;
    }

    if (SocketConnHelper::RecvSocketData(sockFd, response.Data(), payloadLen, CLI_CLIENT_IO_TIMEOUT_MS) != payloadLen) {
        CLI_LOG("Failed to recv server msg\n");
        return -1;
    }
    response.SetDataLen(payloadLen);
    return 0;
}

int CLIClient::Query(CLIArgsParser::ParsedArgs &args, CLIMessageBuffer &response)
{
    int sockFd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sockFd < 0) {
        CLI_LOG("Failed to create CLI socket: %s\n", Func::Error2Str(errno));
        return -1;
    }

    auto guard = MakeScopeExit([sockFd]() { ::close(sockFd); });

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';
    strncpy(addr.sun_path + 1, server_path_.c_str(), sizeof(addr.sun_path) - 1);

    addr.sun_path[sizeof(addr.sun_path) - 1] = '\0';
    if (connect(sockFd, static_cast<const sockaddr *>(static_cast<const void *>(&addr)), sizeof(addr)) < 0) {
        CLI_LOG("Failed to connect to CLI server for pid %u: %s\n", target_pid_, Func::Error2Str(errno));
        return -1;
    }

    if (SetSocketTimeout(sockFd) != 0) {
        return -1;
    }

    int ret = 0;
    if (args.command == CLICommand::STAT) {
        ret = QueryStat(sockFd, response);
        return ret;
    }

    if (args.command == CLICommand::IOBUF) {
        return QueryIobuf(sockFd, response);
    }

    if (args.command == CLICommand::DELAY) {
        ret = ProcessDelayQuery(sockFd, response, args);
        return ret;
    }
    return 0;
}

int CLIClient::SetSocketTimeout(int sockFd) const
{
    struct timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 0;

    if (LibcApi::setsockopt(sockFd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        CLI_LOG("Failed to set SO_RCVTIMEO: %s\n", Func::Error2Str(errno));
        return -1;
    }

    if (LibcApi::setsockopt(sockFd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0) {
        CLI_LOG("Failed to set SO_SNDTIMEO: %s\n", Func::Error2Str(errno));
        return -1;
    }

    return 0;
}
} // namespace ubs
} // namespace ock
