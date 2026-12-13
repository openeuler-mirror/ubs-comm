/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 *
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef UBS_COMM_CLI_MESSAGE_HEADER_H
#define UBS_COMM_CLI_MESSAGE_HEADER_H

#include <cstdint>

namespace ock {
namespace ubs {

constexpr uint32_t CLI_MAX_RESPONSE_SIZE = 32U * 1024 * 1024;

enum class CLICommand : uint8_t {
    INVALID = 0,
    STAT = 2,
    DELAY = 3,
    IOBUF = 4,
};

enum class CLITypeParam : uint8_t {
    INVALID = 0,
    TRACE_OP_QUERY = 1,
    TRACE_OP_RESET = 2,
    TRACE_OP_ENABLE_TRACE = 3,
};

enum class CLIErrorCode : uint8_t {
    OK = 0,
    INTERNAL_ERROR = 1
};

struct __attribute__((packed)) CLIControlHeader {
    CLICommand cmd_id;
    CLIErrorCode error_code;
    uint32_t data_size;
    CLITypeParam type;

    void Reset()
    {
        *this = {};
    }
};

static_assert(sizeof(CLIControlHeader) == 7, "CLI control header layout");

struct __attribute__((packed)) CLIDelayHeader {
    int32_t retCode;
    uint32_t tracePointDataSize;
    CLIDelayHeader()
    {
        retCode = 0;
        tracePointDataSize = 0;
    }
};

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_CLI_MESSAGE_HEADER_H
