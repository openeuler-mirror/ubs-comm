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

#ifndef UBS_COMM_CLI_MESSAGE_BUFFER_H
#define UBS_COMM_CLI_MESSAGE_BUFFER_H

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace ock {
namespace ubs {

class CLIMessageBuffer {
public:
    CLIMessageBuffer() = default;
    ~CLIMessageBuffer()
    {
        if (buf_ != nullptr) {
            std::free(buf_);
        }
    }

    inline uint32_t DataLen() const
    {
        return data_len_;
    }

    inline void *Data() const
    {
        return buf_;
    }
    inline bool SetDataLen(uint32_t len)
    {
        if (len > buf_len_) {
            std::printf("Invalid datalen\n");
            return false;
        }
        data_len_ = len;
        return true;
    }

    bool AllocateIfNeed(uint32_t newSize)
    {
        if (newSize == 0) {
            std::printf("Invalid msg size %d alloc failed\n", newSize);
            return false;
        }
        if (newSize > buf_len_) {
            std::free(buf_);
            data_len_ = 0;
            buf_ = std::malloc(newSize);
            buf_len_ = buf_ != nullptr ? newSize : 0;
            return buf_ != nullptr;
        }

        return true;
    }

    CLIMessageBuffer(const CLIMessageBuffer &) = delete;
    CLIMessageBuffer(CLIMessageBuffer &&) = delete;
    CLIMessageBuffer &operator=(const CLIMessageBuffer &) = delete;
    CLIMessageBuffer &operator=(CLIMessageBuffer &&) = delete;

private:
    uint32_t buf_len_ = 0;
    uint32_t data_len_ = 0;
    void *buf_ = nullptr;
};

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_CLI_MESSAGE_BUFFER_H
