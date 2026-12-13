/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 *
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef UBS_COMM_UBSOCKET_ALLOC_FIXED_SIZE_STATS_H
#define UBS_COMM_UBSOCKET_ALLOC_FIXED_SIZE_STATS_H

#include <cstdint>

namespace ock {
namespace ubs {

struct FixedAllocatorStats {
    uint64_t reserved_bytes = 0;
    uint64_t mini_total_blocks = 0;
    uint64_t mini_global_free_blocks = 0;
    uint64_t direct_total_bytes = 0;
    uint64_t direct_free_bytes = 0;
    bool reserved_valid = false;
    bool mini_valid = false;
    bool direct_valid = false;
};

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_ALLOC_FIXED_SIZE_STATS_H
