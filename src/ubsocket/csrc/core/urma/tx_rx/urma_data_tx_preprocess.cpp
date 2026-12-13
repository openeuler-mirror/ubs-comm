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

#if UBS_ENABLE_MERGE_TX_PLAN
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
#endif

DataTxPreprocess::DataTxPreprocess() noexcept
{
    pool = UrmaBackend::Instance().GetAllocator();
    if (pool != nullptr) {
        mini_block_size = pool->get_mini_block_size();
        full_io_size = mini_block_size - sizeof(Block);
    }
}

bool DataTxPreprocess::Prepare(const struct iovec *iov, int iovcnt, bool need_block_refs) noexcept
{
    Reset();
    if (UNLIKELY(pool == nullptr)) {
        pool = UrmaBackend::Instance().GetAllocator();
        if (pool != nullptr) {
            mini_block_size = pool->get_mini_block_size();
            full_io_size = mini_block_size - sizeof(Block);
        }
    }
    if (iov == nullptr || iovcnt <= 0) {
        return false;
    }

    real_iov_cnt = 0;
    for (int i = 0; i < iovcnt; ++i) {
        if (UNLIKELY(iov[i].iov_base == nullptr || iov[i].iov_len == 0)) {
            continue;
        }

        total_bytes += iov[i].iov_len;
        real_iov[real_iov_cnt].iov_base = iov[i].iov_base;
        real_iov[real_iov_cnt].iov_len = iov[i].iov_len;
        if (need_block_refs && pool != nullptr) {
            const uintptr_t addr = reinterpret_cast<uintptr_t>(iov[i].iov_base);
            const uintptr_t block_head = pool->get_mini_block_head(addr);
            block_refs[real_iov_cnt].block = reinterpret_cast<Block *>(block_head);
            block_refs[real_iov_cnt].offset = static_cast<uint32_t>(addr - (block_head + sizeof(Block)));
            block_refs[real_iov_cnt].length = static_cast<uint32_t>(iov[i].iov_len);
        }
        real_iov_cnt++;
        if (iov[i].iov_len <= URMA_COMPOSE_TINY_IO_MAX) {
            tiny_iov_cnt++;
        } else if (iov[i].iov_len <= UrmaSetting::UBS_INLINE_DATA_THRESHOLD) {
            small_iov_cnt++;
        } else if (iov[i].iov_len < UrmaSetting::URMA_MEDIUM_IO_MAX_SIZE) {
            medium_iov_cnt++;
        } else {
            large_iov_cnt++;
        }

        const uintptr_t addr = reinterpret_cast<uintptr_t>(iov[i].iov_base);
        if (UNLIKELY(pool != nullptr && !pool->InRange(addr, iov[i].iov_len))) {
            all_in_range = false;
        }

        if (real_iov_cnt >= UrmaSetting::MAX_TX_IOV_CNT) {
            break;
        }
    }
    block_refs_valid = need_block_refs && pool != nullptr;
    return true;
}

#if UBS_ENABLE_MERGE_TX_PLAN
void DataTxPreprocess::PrepareMergeView(const struct iovec *iov, int iovcnt) noexcept
{
    merge_sorted_cnt = 0;
    const int n = std::min(iovcnt, UrmaSetting::MAX_TX_IOV_CNT);
    if (iov == nullptr || n <= 0 || pool == nullptr || mini_block_size <= sizeof(Block)) {
        for (int i = 0; i < n; ++i) {
            merge_block_head[i] = 0;
            merge_span_end[i] = 0;
        }
        return;
    }
    PrepareMergeBlockInfo(iov, n);
    PrepareMergeSortedRanges(iov, n);
}

void DataTxPreprocess::PrepareMergeBlockInfo(const struct iovec *iov, int n) noexcept
{
    uintptr_t range_heads[UrmaSetting::MAX_TX_IOV_CNT];
    uintptr_t range_span_ends[UrmaSetting::MAX_TX_IOV_CNT];
    int range_cnt = 0;

    for (int i = 0; i < n; ++i) {
        merge_block_head[i] = 0;
        merge_range_idx[i] = -1;
        if (iov[i].iov_base == nullptr || iov[i].iov_len == 0) {
            continue;
        }
        const uintptr_t addr = reinterpret_cast<uintptr_t>(iov[i].iov_base);
        const uintptr_t end = addr + iov[i].iov_len;
        if (!pool->InRange(addr, iov[i].iov_len)) {
            continue;
        }
        const uintptr_t head = pool->get_mini_block_head(addr);
        if (head == 0 || end > head + mini_block_size) {
            continue; /* not pool-resident, or spans more than one mini block */
        }
        merge_block_head[i] = head;
        int idx = FindBlockRange(range_heads, range_cnt, head);
        if (idx < 0) {
            idx = range_cnt;
            range_heads[range_cnt] = head;
            range_span_ends[range_cnt] = end;
            ++range_cnt;
        } else if (end > range_span_ends[idx]) {
            range_span_ends[idx] = end;
        }
        merge_range_idx[i] = static_cast<int16_t>(idx);
    }

    for (int i = 0; i < n; ++i) {
        const int idx = merge_range_idx[i];
        merge_span_end[i] = idx >= 0 ? range_span_ends[idx] : 0;
    }
}

void DataTxPreprocess::PrepareMergeSortedRanges(const struct iovec *iov, int n) noexcept
{
    struct StartEnd {
        uintptr_t start;
        uintptr_t end;
    };
    StartEnd sorted[UrmaSetting::MAX_TX_IOV_CNT];
    int sorted_cnt = 0;
    for (int i = 0; i < n; ++i) {
        if (iov[i].iov_base == nullptr || iov[i].iov_len == 0) {
            continue;
        }
        const uintptr_t start = reinterpret_cast<uintptr_t>(iov[i].iov_base);
        sorted[sorted_cnt].start = start;
        sorted[sorted_cnt].end = start + iov[i].iov_len;
        ++sorted_cnt;
    }
    std::sort(sorted, sorted + sorted_cnt, [](const StartEnd &a, const StartEnd &b) { return a.start < b.start; });
    uintptr_t prefix_max = 0;
    for (int i = 0; i < sorted_cnt; ++i) {
        merge_sorted_start[i] = sorted[i].start;
        merge_sorted_end[i] = sorted[i].end;
        if (sorted[i].end > prefix_max) {
            prefix_max = sorted[i].end;
        }
        merge_prefix_max_end[i] = prefix_max;
    }
    merge_sorted_cnt = sorted_cnt;
}
#endif /* UBS_ENABLE_MERGE_TX_PLAN */

void DataTxPreprocess::Reset() noexcept
{
    total_bytes = 0;
    real_iov_cnt = 0;
    tiny_iov_cnt = 0;
    small_iov_cnt = 0;
    medium_iov_cnt = 0;
    large_iov_cnt = 0;
    all_in_range = true;
    block_refs_valid = false;
}

} // namespace urma
} // namespace ubs
} // namespace ock
