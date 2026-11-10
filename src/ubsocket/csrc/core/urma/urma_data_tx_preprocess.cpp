/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include "urma_data_tx_preprocess.h"

#include <algorithm>

#include "common/ubsocket_defines.h"
#include "iobuf/ubsocket_iobuf.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {
int FindBlockRange(const uintptr_t *heads, int count, uintptr_t head) noexcept
{
    for (int i = 0; i < count; ++i) {
        if (heads[i] == head) {
            return i;
        }
    }
    return -1;
}
} // namespace

DataTxPreprocess::DataTxPreprocess() noexcept
{
    pool = UrmaBackend::Instance().GetAllocator();
    if (pool != nullptr) {
        miniBlockSize = pool->get_mini_block_size();
        fullIoSize = miniBlockSize - sizeof(Block);
    }
}

bool DataTxPreprocess::Prepare(const struct iovec *iov, int iovcnt, bool needBlockRefs) noexcept
{
    Reset();
    if (UNLIKELY(pool == nullptr)) {
        pool = UrmaBackend::Instance().GetAllocator();
        if (pool != nullptr) {
            miniBlockSize = pool->get_mini_block_size();
            fullIoSize = miniBlockSize - sizeof(Block);
        }
    }
    if (iov == nullptr || iovcnt <= 0) {
        return false;
    }

    realIovCnt = 0;
    for (auto i = 0U; i < iovcnt; i++) {
        if (UNLIKELY(iov[i].iov_base == nullptr || iov[i].iov_len == 0)) {
            continue;
        }

        totalBytes += iov[i].iov_len;
        realIov[realIovCnt].iov_base = iov[i].iov_base;
        realIov[realIovCnt].iov_len = iov[i].iov_len;
        if (needBlockRefs && pool != nullptr) {
            const uintptr_t addr = reinterpret_cast<uintptr_t>(iov[i].iov_base);
            const uintptr_t blockHead = pool->get_mini_block_head(addr);
            blockRefs[realIovCnt].block = reinterpret_cast<Block *>(blockHead);
            blockRefs[realIovCnt].offset = static_cast<uint32_t>(addr - (blockHead + sizeof(Block)));
            blockRefs[realIovCnt].length = static_cast<uint32_t>(iov[i].iov_len);
        }
        realIovCnt++;
        if (iov[i].iov_len <= URMA_COMPOSE_TINY_IO_MAX) {
            tinyIovCnt++;
        } else if (iov[i].iov_len <= UrmaSetting::UBS_INLINE_DATA_THRESHOLD) {
            smallIovCnt++;
        } else if (iov[i].iov_len < UrmaSetting::URMA_MEDIUM_IO_MAX_SIZE) {
            mediumIovCnt++;
        } else {
            largeIovCnt++;
        }

        const uintptr_t addr = reinterpret_cast<uintptr_t>(iov[i].iov_base);
        if (UNLIKELY(pool != nullptr && !pool->InRange(addr, iov[i].iov_len))) {
            allInRange = false;
        }

        if (realIovCnt >= UrmaSetting::MAX_TX_IOV_CNT) {
            break;
        }
    }
    blockRefsValid = needBlockRefs && pool != nullptr;
    return true;
}

void DataTxPreprocess::PrepareMergeView(const struct iovec *iov, int iovcnt) noexcept
{
    mergeSortedCnt = 0;
    const int n = std::min(iovcnt, UrmaSetting::MAX_TX_IOV_CNT);
    if (iov == nullptr || n <= 0 || pool == nullptr || miniBlockSize <= sizeof(Block)) {
        for (int i = 0; i < n; ++i) {
            mergeBlockHead[i] = 0;
            mergeSpanEnd[i] = 0;
        }
        return;
    }
    PrepareMergeBlockInfo(iov, n);
    PrepareMergeSortedRanges(iov, n);
}

void DataTxPreprocess::PrepareMergeBlockInfo(const struct iovec *iov, int n) noexcept
{
    uintptr_t rangeHeads[UrmaSetting::MAX_TX_IOV_CNT];
    uintptr_t rangeSpanEnds[UrmaSetting::MAX_TX_IOV_CNT];
    int rangeCnt = 0;

    for (int i = 0; i < n; ++i) {
        mergeBlockHead[i] = 0;
        mergeRangeIdx[i] = -1;
        if (iov[i].iov_base == nullptr || iov[i].iov_len == 0) {
            continue;
        }
        const uintptr_t addr = reinterpret_cast<uintptr_t>(iov[i].iov_base);
        const uintptr_t end = addr + iov[i].iov_len;
        if (!pool->InRange(addr, iov[i].iov_len)) {
            continue;
        }
        const uintptr_t head = pool->get_mini_block_head(addr);
        if (head == 0 || end > head + miniBlockSize) {
            continue; /* not pool-resident, or spans more than one mini block */
        }
        mergeBlockHead[i] = head;
        int idx = FindBlockRange(rangeHeads, rangeCnt, head);
        if (idx < 0) {
            idx = rangeCnt;
            rangeHeads[rangeCnt] = head;
            rangeSpanEnds[rangeCnt] = end;
            ++rangeCnt;
        } else if (end > rangeSpanEnds[idx]) {
            rangeSpanEnds[idx] = end;
        }
        mergeRangeIdx[i] = static_cast<int16_t>(idx);
    }

    for (int i = 0; i < n; ++i) {
        const int idx = mergeRangeIdx[i];
        mergeSpanEnd[i] = idx >= 0 ? rangeSpanEnds[idx] : 0;
    }
}

void DataTxPreprocess::PrepareMergeSortedRanges(const struct iovec *iov, int n) noexcept
{
    struct StartEnd {
        uintptr_t start;
        uintptr_t end;
    };
    StartEnd sorted[UrmaSetting::MAX_TX_IOV_CNT];
    int sortedCnt = 0;
    for (int i = 0; i < n; ++i) {
        if (iov[i].iov_base == nullptr || iov[i].iov_len == 0) {
            continue;
        }
        const uintptr_t start = reinterpret_cast<uintptr_t>(iov[i].iov_base);
        sorted[sortedCnt].start = start;
        sorted[sortedCnt].end = start + iov[i].iov_len;
        ++sortedCnt;
    }
    std::sort(sorted, sorted + sortedCnt, [](const StartEnd &a, const StartEnd &b) { return a.start < b.start; });
    uintptr_t prefixMax = 0;
    for (int i = 0; i < sortedCnt; ++i) {
        mergeSortedStart[i] = sorted[i].start;
        mergeSortedEnd[i] = sorted[i].end;
        if (sorted[i].end > prefixMax) {
            prefixMax = sorted[i].end;
        }
        mergePrefixMaxEnd[i] = prefixMax;
    }
    mergeSortedCnt = sortedCnt;
}

void DataTxPreprocess::Reset() noexcept
{
    totalBytes = 0;
    realIovCnt = 0;
    tinyIovCnt = 0;
    smallIovCnt = 0;
    mediumIovCnt = 0;
    largeIovCnt = 0;
    allInRange = true;
    blockRefsValid = false;
}

} // namespace urma
} // namespace ubs
} // namespace ock
