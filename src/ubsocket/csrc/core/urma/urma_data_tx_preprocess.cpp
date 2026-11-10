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

DataTxPreprocess::DataTxPreprocess() noexcept
{
    pool = UrmaBackend::Instance().GetAllocator();
    if (pool != nullptr) {
        miniBlockSize = pool->get_mini_block_size();
        fullIoSize = miniBlockSize - sizeof(Block);
    }
}

bool DataTxPreprocess::Prepare(const struct iovec *iov, int iovcnt) noexcept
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

    struct BlockRange {
        uintptr_t head;
        uintptr_t spanEnd;
    };
    BlockRange ranges[UrmaSetting::MAX_TX_IOV_CNT];
    int rangeCnt = 0;

    for (int i = 0; i < n; ++i) {
        mergeBlockHead[i] = 0;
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
        int idx = -1;
        for (int r = 0; r < rangeCnt; ++r) {
            if (ranges[r].head == head) {
                idx = r;
                break;
            }
        }
        if (idx < 0) {
            ranges[rangeCnt].head = head;
            ranges[rangeCnt].spanEnd = end;
            ++rangeCnt;
        } else if (end > ranges[idx].spanEnd) {
            ranges[idx].spanEnd = end;
        }
    }

    for (int i = 0; i < n; ++i) {
        mergeSpanEnd[i] = 0;
        const uintptr_t head = mergeBlockHead[i];
        if (head == 0) {
            continue;
        }
        for (int r = 0; r < rangeCnt; ++r) {
            if (ranges[r].head == head) {
                mergeSpanEnd[i] = ranges[r].spanEnd;
                break;
            }
        }
    }

    /* Sorted iov starts/ends (all valid entries, pool-resident or not) for the copy-bound binary
     * search. n <= MAX_TX_IOV_CNT, so the fixed arrays are large enough. */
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
}

} // namespace urma
} // namespace ubs
} // namespace ock
