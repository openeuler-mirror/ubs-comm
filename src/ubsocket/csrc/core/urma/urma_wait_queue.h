/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of the software at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef UBS_COMM_URMA_WAIT_QUEUE_H
#define UBS_COMM_URMA_WAIT_QUEUE_H

#include <atomic>
#include <cassert>
#include <cstdint>

namespace ock {
namespace ubs {
namespace urma {

constexpr uint32_t WAIT_QUEUE_SINK_EMPTY = UINT32_MAX;

struct WaitNode {
    WaitNode *prev{nullptr};
    WaitNode *next{nullptr};
    void (*wake_cb)(void *ctx){nullptr};
    void *wake_ctx{nullptr};
    std::atomic<uint32_t> *grant_sink{nullptr};
    std::atomic<bool> in_queue{false};
};

class WaitQueueSpinLock {
public:
    WaitQueueSpinLock() : flag_(ATOMIC_FLAG_INIT) {}

    void Lock()
    {
        while (flag_.test_and_set(std::memory_order_acquire)) {
        }
    }

    void Unlock()
    {
        flag_.clear(std::memory_order_release);
    }

    bool TryLock()
    {
        return !flag_.test_and_set(std::memory_order_acquire);
    }

private:
    std::atomic_flag flag_;
};

class WaitQueueLockGuard {
public:
    explicit WaitQueueLockGuard(WaitQueueSpinLock &lock) : lock_(lock)
    {
        lock_.Lock();
    }

    ~WaitQueueLockGuard()
    {
        lock_.Unlock();
    }

    WaitQueueLockGuard(const WaitQueueLockGuard &) = delete;
    WaitQueueLockGuard &operator=(const WaitQueueLockGuard &) = delete;

private:
    WaitQueueSpinLock &lock_;
};

class WaitQueue {
public:
    WaitQueue() = default;

    ~WaitQueue()
    {
        assert(head_ == nullptr && tail_ == nullptr && waiter_count_.load(std::memory_order_relaxed) == 0);
    }

    WaitQueue(const WaitQueue &) = delete;
    WaitQueue &operator=(const WaitQueue &) = delete;

    bool HasWaiters() const
    {
        return waiter_count_.load(std::memory_order_relaxed) != 0;
    }

    uint32_t WaiterCount() const
    {
        return waiter_count_.load(std::memory_order_acquire);
    }

    bool Enqueue(WaitNode *node)
    {
        if (node == nullptr) {
            return false;
        }
        WaitQueueLockGuard guard(lock_);
        if (node->in_queue.load(std::memory_order_relaxed)) {
            return false;
        }
        node->prev = tail_;
        node->next = nullptr;
        if (tail_ != nullptr) {
            tail_->next = node;
        } else {
            head_ = node;
        }
        tail_ = node;
        node->in_queue.store(true, std::memory_order_release);
        waiter_count_.fetch_add(1, std::memory_order_release);
        return true;
    }

    bool Unlink(WaitNode *node)
    {
        if (node == nullptr) {
            return false;
        }
        WaitQueueLockGuard guard(lock_);
        if (!node->in_queue.load(std::memory_order_relaxed)) {
            return false;
        }
        RemoveLocked(node);
        return true;
    }

    template <typename GrantPolicy>
    void OnRelease(GrantPolicy &policy)
    {
        if (!HasWaiters()) {
            return;
        }
        WaitNode *granted = nullptr;
        {
            WaitQueueLockGuard guard(lock_);
            WaitNode *head = head_;
            if (head == nullptr) {
                return;
            }
            if (!policy.TryGrant(head)) {
                return;
            }
            RemoveLocked(head);
            granted = head;
        }
        if (granted->wake_cb != nullptr) {
            granted->wake_cb(granted->wake_ctx);
        }
    }

private:
    void RemoveLocked(WaitNode *node)
    {
        if (node->prev != nullptr) {
            node->prev->next = node->next;
        } else {
            head_ = node->next;
        }
        if (node->next != nullptr) {
            node->next->prev = node->prev;
        } else {
            tail_ = node->prev;
        }
        node->prev = nullptr;
        node->next = nullptr;
        node->in_queue.store(false, std::memory_order_release);
        waiter_count_.fetch_sub(1, std::memory_order_release);
    }

    WaitNode *head_{nullptr};
    WaitNode *tail_{nullptr};
    std::atomic<uint32_t> waiter_count_{0};
    WaitQueueSpinLock lock_;
};

}
}
}

#endif
