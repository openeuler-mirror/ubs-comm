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
#ifndef UBS_COMM_URMA_SEND_BUF_H
#define UBS_COMM_URMA_SEND_BUF_H

#include <cstddef>
#include <cstdint>
#include <memory>

#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

class UrmaSocket;
class IntermediateBufPool;

/*
 * One acquired send-buffer region. `buf_id` is the opaque value stamped into the wire
 * (UrmaMessageHead::data_offset and WriteImmData::buffer_offset):
 *   - dedicate conn-buf: offset / URMA_SND_BUFF_ALLOC_UNIT
 *   - shared conn-buf:      page index
 * `size` is the allocated byte count (ring) or the fixed page size (shared).
 */
struct SendBufRef {
    uint8_t *addr{nullptr};          /* region start */
    urma_target_seg_t *seg{nullptr}; /* local target segment backing the region */
    uint64_t buf_id{0};              /* wire send-buffer id */
    uint32_t size{0};                /* allocated bytes */
};

/* Resolved ACK target: head slot + release information. */
struct AckSlot {
    UrmaMessageHead *head{nullptr};
    uint64_t buf_id{0}; /* wire send-buffer id */
    uint32_t message_size{0};
};

/* Callback used by the provider when a socket closes while send buffers are still in flight. */
struct InFlightReleaseSink {
    void *ctx{nullptr};
    void (*release)(void *ctx, UrmaMessageHead *head) noexcept {nullptr};
};

/*
 * Send-buffer strategy base. Concrete implementations (ring / shared conn-buf) are bound to a
 * socket at initialization and dispatched virtually from the send path.
 */
class SendBufProvider {
public:
    virtual ~SendBufProvider() = default;

    /*
     * Acquire a region of at least `min_size` bytes, preferring up to `max_size`.
     * Returns false when fewer than `min_size` bytes are available.
     */
    virtual bool Acquire(uint32_t min_size, uint32_t max_size, SendBufRef &ref) noexcept = 0;
    /* Release a region that was acquired but never handed to the peer. */
    virtual void Release(uint64_t buf_id, uint32_t size) noexcept = 0;
    /* Resolve a wire buf_id from an ACK to its head slot. Returns {nullptr,...} on failure. */
    virtual AckSlot ResolveAck(uint64_t buf_id) noexcept = 0;
    /* Release a region after its ACK has been validated. */
    virtual void ReleaseOnAck(const AckSlot &slot) noexcept = 0;
    virtual bool Writable() const noexcept = 0;
    virtual void OnSocketClose(InFlightReleaseSink &sink) noexcept = 0;
    /* Proactively cancel a queued send waiter on local close (idempotent). */
    virtual void CancelWait() noexcept {}
};

/* Dedicated send buffer provider (dedicate conn-buf mode). */
std::unique_ptr<SendBufProvider> CreateDedicatedSendBufProvider(UrmaSocket &sock) noexcept;

/* Shared conn-buf send buffer provider backed by the global arena. */
std::unique_ptr<SendBufProvider> CreateSharedConnBufSendBufProvider(UrmaSocket &sock,
                                                                    IntermediateBufPool &pool) noexcept;

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_SEND_BUF_H
