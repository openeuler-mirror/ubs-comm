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
#ifndef UBS_COMM_URMA_DATA_RX_SLOT_H
#define UBS_COMM_URMA_DATA_RX_SLOT_H

#include <pthread.h>
#include <atomic>
#include <cstdint>
#include <vector>

#include "fc/urma_fc_rx_credit_limiter.h"
#include "iobuf/ubsocket_iobuf.h"
#include "urma_io_buf_pool.h"
#include "urma_socket.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

class UrmaRxOps;

/*
 * Receive slot state machine for tracking per-message lifecycle:
 *   IDLE      --(WRITE_IN_BAND CQE arrives)--> DATA_READY  (inline data, ready to consume)
 *   IDLE      --(PRE_WRITE CQE arrives)------> READING     (RDMA READ issued)
 *   READING   --(RDMA READ CQE completes)----> DATA_READY  (data in blocks, ready to consume)
 *   READING   --(READ chain exceeds credit)--> PARKED      (batch committed, no credit to post the rest)
 *   PARKED    --(credit released)-----------> READING      (FcDrainParkedReads resumes the batches)
 *   DATA_READY--(consumer fully reads)-------> IDLE         (slot freed, seq_no advanced)
 *
 * PARKED keeps the slot/blocks/unposted WR chain, so seq order is untouched; the peer only
 * sees a delayed POST_WRITE.
 */
enum LargeIoRxState : uint8_t {
    URMA_RX_STS_IDLE = 0,
    URMA_RX_STS_READING,
    URMA_RX_STS_DATA_READY,
    URMA_RX_STS_PARKED,
    URMA_RX_STS_COUNT
};

/* seq_no of a slot that tracks no sequence. */
constexpr uint64_t INVALID_SEQ = UINT64_MAX;

/*
 * Accumulator context for BuildReadWrs. Collects constructed RDMA READ
 * work requests and their SGE arrays. Pre-reserves 256 WR slots. Owned by
 * DataSlot::wr_ctx while the chain of that slot is not fully posted.
 */
struct BuildReadWrCtx {
    UrmaIoBufferPool *allocator;
    UrmaSocket *urma_sock;
    uint64_t user_ctx;
    std::vector<urma_jfs_wr_t> wrs;
    std::vector<urma_sge_t> src_sges;
    std::vector<urma_sge_t> dst_sges;
    /* Prefix sums of the per-WR SGE bytes (cum_bytes[k] = bytes of the first k WRs) so the
     * credit limiter charges a batch exactly. Only built when flow control is enabled. */
    std::vector<uint64_t> cum_bytes;
    /* Park KPI: last stall timestamp + total stalls of this chain. */
    uint64_t park_start_ns{0};
    uint32_t park_episodes{0};

    BuildReadWrCtx(UrmaIoBufferPool *alloca, UrmaSocket *sock, uint64_t ctx) noexcept
        : allocator(alloca),
          urma_sock(sock),
          user_ctx(ctx)
    {
        wrs.reserve(256U);
        src_sges.reserve(256U);
        dst_sges.reserve(256U);
        if (UrmaFcRxCreditLimiter::Instance().Enabled()) {
            cum_bytes.reserve(257U);
            cum_bytes.push_back(0);
        }
    }
};

/*
 * Per-message receive state machine entry. How the entries of a connection are stored is a
 * deployment choice (UrmaSetting::UBS_RX_QUEUE_TYPE, see SlotQueue): a per-connection array
 * indexed by seq_no where entries are claimed and vacated in place, or a linked list of pooled
 * nodes. Either way an entry is occupied while rx_state is not IDLE and seq_no names the
 * occupying sequence. rx_state stays atomic so that reading the state needs no lock.
 */
struct alignas(64) DataSlot {
    uint64_t seq_no{INVALID_SEQ};                           /* message sequence number */
    uint64_t write_imm{0};                                  /* WRITE_IMM immediate data (opcode + buffer offset) */
    Block *data_block{nullptr};                             /* chain of received data blocks (PRE_WRITE path) */
    uint64_t start_read_time{0};                            /* timestamp when RDMA READ was issued (for timeout) */
    BuildReadWrCtx *wr_ctx{nullptr};                        /* READ chain not fully posted yet */
    std::atomic<LargeIoRxState> rx_state{URMA_RX_STS_IDLE}; /* current state in the state machine */
    std::atomic<bool> posting{false}; /* batch-resume mutual exclusion: one poster per slot at a time */
    /* Credits booked for the batch currently on the SQ (returned by that batch's CQE).
     * Atomic and claimed with exchange(0): the batch-tail CQE and the teardown/split path
     * may race, and only one of them may return a given batch's charge. */
    std::atomic<uint16_t> held{0};
    uint16_t next_post{0};               /* index of the first WR not yet posted */
    std::atomic<uint32_t> held_bytes{0}; /* exact SGE bytes charged for the held batch */
    DataSlot *next{nullptr};             /* list layout only: link in the in-flight or the free chain */
};
static_assert(sizeof(DataSlot) % 64 == 0, "DataSlot must occupy whole cache lines so array slots stay 64B aligned");
static_assert(sizeof(DataSlot) <= 64, "DataSlot must fit the 64B UrmaDataSlotPool stride");

/*
 * Slot storage of one connection: what the two storage layouts have in common. The layout is
 * chosen once, when the connection is created, from UrmaSetting::UBS_RX_QUEUE_TYPE (see
 * Create()); the rest of UrmaRxOps only deals with this interface and with DataSlot, never
 * with a concrete layout.
 *
 * Every operation may be called concurrently with any other. A layout that needs a lock takes
 * it inside its own operations, so the callers never hold one.
 *
 * A DataSlot pointer handed out by a lookup points to storage owned by the store until
 * ReleaseAll(). Whether it still tracks the sequence it was looked up for is told by seq_no
 * and rx_state: a vacated slot is claimed again for a later sequence in both layouts.
 */
class SlotQueue {
public:
    virtual ~SlotQueue() = default;

    /* Storage with the layout that UrmaSetting::UBS_RX_QUEUE_TYPE selects, neither initialized nor
     * attached to a connection yet. nullptr when out of memory. */
    static SlotQueue *Create() noexcept;

    /* Prepares the storage. Returns 0, or the errno of the failed allocation: every lookup
     * yields nullptr then, which leaves receiving disabled on the connection. */
    virtual int Init() noexcept = 0;

    /* Makes owner the connection that the storage belongs to, so that ReleaseSlot() returns the
     * receive pages of its slots to it. Called once, by the UrmaRxOps constructor that takes the
     * storage over. */
    void Attach(UrmaRxOps &owner) noexcept
    {
        owner_ = &owner;
    }

    /* Slot tracking seq_no, or nullptr when the sequence has no slot. */
    virtual DataSlot *Find(uint64_t seq_no) noexcept = 0;

    /* State of the slot tracking seq_no, IDLE when the sequence has no slot. */
    LargeIoRxState State(uint64_t seq_no) noexcept
    {
        DataSlot *slot = Find(seq_no);
        return slot != nullptr ? slot->rx_state.load(std::memory_order_acquire) : URMA_RX_STS_IDLE;
    }

    /* Slot tracking seq_no, claiming an idle slot (left IDLE with only seq_no set) when the
     * sequence has none yet. A duplicate sequence gets its existing slot back; nullptr when
     * the storage is not available or no slot is free. */
    virtual DataSlot *Insert(uint64_t seq_no) noexcept = 0;

    /* First PARKED slot at or after from_seq in array layout (first PARKED slot of the chain
     * in list layout), or nullptr when no slot is PARKED. */
    virtual DataSlot *FindParked(uint64_t from_seq) noexcept = 0;

    /* Structural operations. A layout that unlinks its slots does so first and vacates them
     * with ReleaseSlot() afterwards, so that no lookup reaches a slot while it is being torn down. */

    /* Retires the slot that the layout keeps at the consume cursor. false when slot is not
     * that slot; nothing is vacated then. */
    virtual bool Retire(DataSlot &slot) noexcept = 0;

    /* Takes slot out of the in-flight set without moving the consume cursor (failure cleanup). */
    virtual void Remove(DataSlot &slot) noexcept = 0;

    /* Vacates every slot that is still in flight. */
    virtual void ReleaseAll() noexcept = 0;

    /* Releases every Block in slot's data_block chain via DecRef() and clears the chain. Used
     * by ReleaseSlot() and by the processing paths of UrmaRxOps that drop the data of a slot on
     * failure. */
    static void ReleaseBlockInSlot(DataSlot &slot) noexcept;

protected:
    SlotQueue() noexcept = default;

    /* Tears slot down and publishes it vacant (IDLE): releases its blocks, returns its batch
     * credits, frees its unposted READ chain and returns the receive page it arrived on. A
     * slot that is vacant already is left alone. */
    void ReleaseSlot(DataSlot &slot) noexcept;

    /* The connection the slots belong to (set by Attach()); only used to return a receive page. */
    UrmaRxOps *owner_ = nullptr;

private:
    /* Returns the credits still charged to slot for its incomplete READ batch and frees its
     * unposted READ chain. */
    static void FcReleaseSlotChargeAndCtx(DataSlot &slot) noexcept;
};

/*
 * Alternative layout, chosen with UBS_RX_QUEUE_TYPE=array: entries indexed by seq_no & mask_ and
 * sized by the in-flight window. Every in-flight sequence owns exactly one entry for its whole
 * lifetime and entries are vacated in place, so the storage never changes shape: lookups need no
 * lock and a DataSlot pointer stays valid until the connection is gone.
 */
class ArraySlotQueue final : public SlotQueue {
public:
    ArraySlotQueue() noexcept = default;

    ~ArraySlotQueue() override;

    int Init() noexcept override;
    DataSlot *Find(uint64_t seq_no) noexcept override;
    DataSlot *Insert(uint64_t seq_no) noexcept override;
    DataSlot *FindParked(uint64_t from_seq) noexcept override;
    bool Retire(DataSlot &slot) noexcept override;
    void Remove(DataSlot &slot) noexcept override;
    void ReleaseAll() noexcept override;

private:
    DataSlot *slots_{nullptr};
    uint64_t count_{0}; /* number of entries in slots_ (0 when the allocation failed) */
    uint64_t mask_{0};  /* count_ - 1 */
};

/*
 * Default layout: a chain of nodes taken from UrmaDataSlotPool, kept in ascending seq_no
 * order. Both chains are guarded by a per-connection spinlock that this class takes around
 * each of its own operations.
 *
 * Node lifetime: a lookup hands out node pointers that the caller keeps using once the
 * operation has returned, so a node must outlive the sequence it tracks. A vacated node is
 * therefore not returned to the pool on its own: it moves to the free chain and Insert() takes
 * it for a later sequence. Only ReleaseAll() returns nodes, so a connection holds no more of
 * them than it has had sequences in flight at the same time (bounded by
 * UrmaSetting::UBS_RX_MAX_IN_FLIGHT).
 */
class ListSlotQueue final : public SlotQueue {
public:
    ListSlotQueue() noexcept = default;

    ~ListSlotQueue() override;

    int Init() noexcept override;
    DataSlot *Find(uint64_t seq_no) noexcept override;
    DataSlot *Insert(uint64_t seq_no) noexcept override;
    DataSlot *FindParked(uint64_t from_seq) noexcept override;
    bool Retire(DataSlot &slot) noexcept override;
    void Remove(DataSlot &slot) noexcept override;
    void ReleaseAll() noexcept override;

private:
    /* Holds the lock for its scope. */
    class LockGuard {
    public:
        explicit LockGuard(pthread_spinlock_t &lock) noexcept : lock_(lock)
        {
            (void)pthread_spin_lock(&lock_);
        }
        LockGuard(const LockGuard &) = delete;
        LockGuard &operator=(const LockGuard &) = delete;
        ~LockGuard()
        {
            (void)pthread_spin_unlock(&lock_);
        }

    private:
        pthread_spinlock_t &lock_;
    };

    /* ---- chain helpers; the caller holds the lock ---- */
    DataSlot *FindOnChain(uint64_t seq_no) noexcept;
    void InsertOnChain(DataSlot &node) noexcept;
    /* ---- helpers that lock themselves ---- */
    /* Appends a node that is on neither chain to the free chain. */
    void PushFree(DataSlot &node) noexcept;
    /* Detaches the in-flight chain followed by the free chain and returns its head. */
    DataSlot *DetachAll() noexcept;
    /* Returns a detached node to the pool. */
    void Recycle(DataSlot &node) noexcept;

    DataSlot *head_{nullptr}; /* in-flight chain, ascending seq_no */
    DataSlot *tail_{nullptr};
    DataSlot *free_head_{nullptr}; /* vacated nodes of this connection, taken again by Insert() */
    DataSlot *free_tail_{nullptr};
    pthread_spinlock_t lock_;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_DATA_RX_SLOT_H
