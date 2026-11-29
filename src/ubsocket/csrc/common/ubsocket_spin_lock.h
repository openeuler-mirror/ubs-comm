/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of this software at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef UBS_COMM_UBSOCKET_SPIN_LOCK_H
#define UBS_COMM_UBSOCKET_SPIN_LOCK_H

#include <atomic>

namespace ock {
namespace ubs {

/* Userspace TAS spinlock, fully inlined on the hot path (no external symbol call like
 * pthread_spin_lock, no futex detour like std::mutex). Only use it where the critical
 * section is a few instructions with no blocking call inside; otherwise contention
 * burns CPU while waiters spin. */
class SpinLock {
public:
    SpinLock() : flag_(ATOMIC_FLAG_INIT) {}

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

class SpinLockGuard {
public:
    explicit SpinLockGuard(SpinLock &lock) : lock_(lock)
    {
        lock_.Lock();
    }

    ~SpinLockGuard()
    {
        lock_.Unlock();
    }

    SpinLockGuard(const SpinLockGuard &) = delete;
    SpinLockGuard &operator=(const SpinLockGuard &) = delete;

private:
    SpinLock &lock_;
};

}
}

#endif
