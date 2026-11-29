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
#ifndef UBS_COMM_URMA_RX_READING_INFLIGHT_H
#define UBS_COMM_URMA_RX_READING_INFLIGHT_H

#include <cstdint>

#include "common/ubsocket_defines.h"

namespace ock {
namespace ubs {
namespace urma {

class UrmaRxReadingInflight {
public:
    /* A READ batch was accepted by the driver (PostSendWr returned URMA_SUCCESS). */
    static ALWAYS_INLINE void Increase() noexcept
    {
        ++Ref();
    }

    /* A READ batch's completion CQE was reaped, whether it succeeded or failed. The guard keeps a
     * completion that lands after Reset() (e.g. across poll rounds) from underflowing the count. */
    static ALWAYS_INLINE void Decrease() noexcept
    {
        auto &count = Ref();
        if (count > 0) {
            --count;
        }
    }

    static ALWAYS_INLINE int64_t Counter() noexcept
    {
        return Ref();
    }

    /* Clear the tracking at the end of a poll() round (or on an unrecoverable poll error); any
     * later completion is ignored by Decrease()'s guard. */
    static ALWAYS_INLINE void Reset() noexcept
    {
        Ref() = 0;
    }

private:
    static ALWAYS_INLINE int64_t &Ref() noexcept
    {
        static thread_local int64_t count = 0;
        return count;
    }
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_RX_READING_INFLIGHT_H
