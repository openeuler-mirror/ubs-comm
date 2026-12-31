/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
 
 * ubs-hcom is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include <unistd.h>
#include <fstream>
#include <thread>

#include "hcom_utils.h"
#include "service_common.h"

namespace ock {
namespace hcom {

NetSpinLock NetUuid::gLock;
uint32_t NetUuid::gSeqNo = 0;
std::atomic<uint32_t> NetUuid::gClientChannelSeqNo{0};
std::atomic<uint32_t> NetUuid::gServerChannelSeqNo{0};

namespace {

/* Process-unique prefix: prefer /dev/urandom, fall back to pid and start time on failure.
 * It does not depend on pid or time buckets, so duplicate ids cannot be produced when pids
 * collide inside containers or the sequence restarts from zero after a process restart. */
uint32_t GenerateUuidProcPrefix()
{
    uint32_t prefix = 0;
    std::ifstream urandom("/dev/urandom", std::ios::in | std::ios::binary);
    if (urandom.is_open()) {
        urandom.read(reinterpret_cast<char *>(&prefix), sizeof(prefix));
        if (!urandom) {
            prefix = 0;
        }
        urandom.close();
    }

    if (prefix == NN_NO0) {
        auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        prefix = static_cast<uint32_t>(now) ^ (static_cast<uint32_t>(getpid()) << NN_NO16);
    }
    return prefix;
}

} // namespace

uint32_t NetUuid::ProcPrefix()
{
    return GenerateUuidProcPrefix();
}

uint64_t NetUuid::GenerateClientChannelId()
{
    uint32_t seqNo = ++gClientChannelSeqNo & CHANNEL_ID_CLIENT_SEQ_MASK;
    if (seqNo == 0) {
        seqNo = ++gClientChannelSeqNo & CHANNEL_ID_CLIENT_SEQ_MASK;
    }

    return static_cast<uint64_t>(seqNo) << NN_NO32;
}

uint64_t NetUuid::NegotiateChannelId(uint64_t channelId)
{
    uint64_t wireId = StripChannelRole(channelId);
    if (static_cast<uint32_t>(wireId) == 0) {
        uint32_t seqNo = ++gServerChannelSeqNo;
        if (seqNo == 0) {
            seqNo = ++gServerChannelSeqNo;
        }
        wireId |= static_cast<uint64_t>(seqNo);
    }

    return MarkServerChannelId(wireId);
}

} // namespace hcom
} // namespace ock
