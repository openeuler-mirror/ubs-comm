/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef UBS_COMM_URMA_JETTY_SHARED_TYPES_H
#define UBS_COMM_URMA_JETTY_SHARED_TYPES_H
#include <atomic>
#include <vector>
#include "core/urma/urma_wrapper.h"

namespace ock {
namespace ubs {
namespace urma {

struct UrmaJettySlotBase {
    UrmaJettyPtr jetty;
    uint32_t bucket_index;
};

struct UrmaSendJettySlot : UrmaJettySlotBase {};
struct UrmaRecvJettySlot : UrmaJettySlotBase {};

template <typename SlotType>
struct UrmaJettySlotBucketBase {
    UrmaContextPtr ctx;
    std::vector<SlotType> slots;
};

struct UrmaSendJettySlotBucket : UrmaJettySlotBucketBase<UrmaSendJettySlot> {};

struct UrmaRecvJettySlotBucket : UrmaJettySlotBucketBase<UrmaRecvJettySlot> {};

class UrmaJettySlotBuckets {
public:
    Result Init(const std::vector<UrmaContextPtr> &ctxs,
                const std::vector<std::vector<UrmaJettyPtr>> &send_jetties_per_ctx,
                const std::vector<std::vector<UrmaJettyPtr>> &recv_jetties_per_ctx) noexcept;

    void UnInit() noexcept;

    Result PickRecvJettySlot(const UrmaContextPtr &context, UrmaRecvJettySlot *recv_jetty_slot) noexcept;

    Result PickSendJettySlot(const UrmaContextPtr &context, UrmaSendJettySlot *send_jetty_slot) noexcept;

private:
    std::vector<std::atomic<uint32_t>> send_slot_indexes_;
    std::vector<std::atomic<uint32_t>> recv_slot_indexes_;
    std::vector<UrmaSendJettySlotBucket> send_jetty_slot_buckets_;
    std::vector<UrmaRecvJettySlotBucket> recv_jetty_slot_buckets_;
};

/**
 * @brief One resolved target jetty together with its resolution identity
 */
struct UrmaTargetJetty {
    UrmaContextPtr ctx;
    urma_target_jetty_t *jetty{nullptr};
    urma_jetty_id_t peer_jetty_id{}; /* raw jetty id of the peer the target was resolved for */
    uint32_t peer_token = 0;         /* jfr token of the peer the target was resolved for */
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif //UBS_COMM_URMA_JETTY_SHARED_TYPES_H
