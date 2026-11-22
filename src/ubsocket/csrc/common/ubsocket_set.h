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
#ifndef UBS_COMM_UBSOCKET_SET_H
#define UBS_COMM_UBSOCKET_SET_H

#include "ubsocket_defines.h"
#include "ubsocket_leaky_singleton.h"
#include "ubsocket_logger.h"
#include "ubsocket_ref.h"

#include <sys/resource.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace ock {
namespace ubs {

/*
 * fd -> 对象注册表。
 *
 * 并发约束(重要): GetItem 的"读取槽位 + IncreaseRef"必须与槽位摘除(OverrideItem/
 * RemoveItem/ReleaseAll)串行, 否则存在这样的 use-after-free 窗口:
 *   读者 load 到指针 P -> 写者 exchange 置空并释放最后一个基引用, delete P ->
 *   读者对已释放内存 IncreaseRef, 随后把悬垂指针交给调用方。
 * 线上表现为 EpollCtlAdd 对已析构的 UrmaSocket 做虚调用(IsBindRemote)并 SIGSEGV。
 *
 * 实现: 按 idx 分片加锁。读者在分片锁内完成 load + IncreaseRef; 写者在分片锁内完成
 * exchange, 出锁后再释放旧对象的基引用(析构可能重入其它模块, 不能持锁执行)。
 * 临界区只有几次原子操作, 开销相对 I/O 路径可忽略。
 */
template <typename T>
class ArraySet : public LeakySingleton<ArraySet<T>> {
    friend LeakySingleton<ArraySet>;

public:
    static constexpr uint32_t LOCK_SHARD_BITS = 8;
    static constexpr uint32_t LOCK_SHARD_COUNT = 1U << LOCK_SHARD_BITS;

    static ArraySet &GetInstance()
    {
        return LeakySingleton<ArraySet>::Instance();
    }

    int Init()
    {
        std::lock_guard<std::mutex> guard(init_mutex_);
        if (capacity_ != 0) {
            UBS_VLOG_WARN("ArraySet already initialized, capacity: %u\n", capacity_);
            return 0;
        }
        struct rlimit rl;
        if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
            UBS_VLOG_ERR("ArraySet Init getrlimit failed, errno: %d\n", errno);
            return -1;
        }
        const uint32_t capacity =
            std::min(static_cast<uint32_t>(rl.rlim_cur), static_cast<uint32_t>(FD_CAPACITY_HARD_LIMIT));
        if (capacity == 0) {
            UBS_VLOG_ERR("ArraySet Init invalid capacity: 0 (rlim_cur: %llu)\n",
                         static_cast<unsigned long long>(rl.rlim_cur));
            return -1;
        }
        std::unique_ptr<std::atomic<T *>[]> objects(new std::atomic<T *>[capacity]());
        std::unique_ptr<std::mutex[]> shards(new std::mutex[LOCK_SHARD_COUNT]);
        set_obj_ = std::move(objects);
        lock_shards_ = std::move(shards);
        /* 所有成员就绪后再发布 capacity_, 避免并发读者看到半初始化状态 */
        capacity_ = capacity;
        UBS_VLOG_DEBUG("ArraySet Init capacity: %u (rlim_cur: %llu, hard_limit: %u)\n", capacity_,
                       static_cast<unsigned long long>(rl.rlim_cur), static_cast<uint32_t>(FD_CAPACITY_HARD_LIMIT));
        return 0;
    }

    ALWAYS_INLINE Ref<T> GetItem(int idx)
    {
        if (idx < 0 || static_cast<uint32_t>(idx) >= capacity_) {
            return Ref<T>();
        }
        std::lock_guard<std::mutex> guard(ShardOf(idx));
        T *item = set_obj_[idx].load(std::memory_order_acquire);
        if (item == nullptr) {
            return Ref<T>();
        }
        item->IncreaseRef();
        return Ref<T>::Adopt(item);
    }

    ALWAYS_INLINE T *GetRawItem(int idx)
    {
        if (idx < 0 || static_cast<uint32_t>(idx) >= capacity_) {
            return nullptr;
        }
        return set_obj_[idx].load(std::memory_order_acquire);
    }

    Ref<T> OverrideItem(int idx, T *new_item)
    {
        if (idx < 0 || static_cast<uint32_t>(idx) >= capacity_) {
            return Ref<T>();
        }
        if (new_item != nullptr) {
            new_item->IncreaseRef();
        }
        T *old_item = nullptr;
        {
            std::lock_guard<std::mutex> guard(ShardOf(idx));
            old_item = set_obj_[idx].exchange(new_item, std::memory_order_acq_rel);
        }
        /* 槽位基引用的所有权移交给返回值; 析构可能重入其它模块, 在锁外执行 */
        return Ref<T>::Adopt(old_item);
    }

    /*
     * 仅当槽位当前仍是 expected 时才替换为 new_item(比较交换语义), 返回是否替换成功。
     * fd 号会被内核复用, 旧连接(建链状态机/降级/失败清理)不得无条件覆盖新连接注册的对象。
     * expected 只参与指针比较, 不解引用; 传 nullptr 表示"槽位必须为空"。
     */
    bool OverrideItemIf(int idx, const T *expected, T *new_item)
    {
        if (idx < 0 || static_cast<uint32_t>(idx) >= capacity_) {
            return false;
        }
        if (new_item != nullptr) {
            new_item->IncreaseRef();
        }
        T *old_item = nullptr;
        bool matched = false;
        {
            std::lock_guard<std::mutex> guard(ShardOf(idx));
            matched = (set_obj_[idx].load(std::memory_order_acquire) == expected);
            if (matched) {
                old_item = set_obj_[idx].exchange(new_item, std::memory_order_acq_rel);
            }
        }
        if (!matched) {
            if (new_item != nullptr) {
                new_item->DecreaseRef(); /* 归还本函数新增的引用 */
            }
            return false;
        }
        if (old_item != nullptr) {
            old_item->DecreaseRef();
        }
        return true;
    }

    Ref<T> RemoveItem(int idx)
    {
        if (idx < 0 || static_cast<uint32_t>(idx) >= capacity_) {
            return Ref<T>();
        }
        T *item = nullptr;
        {
            std::lock_guard<std::mutex> guard(ShardOf(idx));
            item = set_obj_[idx].exchange(nullptr, std::memory_order_acq_rel);
        }
        /* 基引用所有权移交给返回值 */
        return Ref<T>::Adopt(item);
    }

    void ReleaseAll()
    {
        for (uint32_t i = 0; i < capacity_; ++i) {
            T *old_item = nullptr;
            {
                std::lock_guard<std::mutex> guard(ShardOf(static_cast<int>(i)));
                old_item = set_obj_[i].exchange(nullptr, std::memory_order_acq_rel);
            }
            if (old_item != nullptr) {
                old_item->DecreaseRef();
            }
        }
    }

    void ForEach(const std::function<void(int fd, T *)> &callback)
    {
        for (uint32_t i = 0; i < capacity_; ++i) {
            Ref<T> ref = GetItem(static_cast<int>(i));
            T *p = ref.Get();
            if (p != nullptr) {
                callback(static_cast<int>(i), p);
            }
        }
    }

    size_t Size()
    {
        size_t count = 0;
        for (uint32_t i = 0; i < capacity_; ++i) {
            if (set_obj_[i].load(std::memory_order_acquire) != nullptr) {
                count++;
            }
        }
        return count;
    }

    uint32_t Capacity() const
    {
        return capacity_;
    }

private:
    ArraySet() = default;

    ~ArraySet()
    {
        ReleaseAll();
    }

    ArraySet(const ArraySet &) = delete;
    ArraySet &operator=(const ArraySet &) = delete;

    ALWAYS_INLINE std::mutex &ShardOf(int idx) noexcept
    {
        return lock_shards_[static_cast<uint32_t>(idx) & (LOCK_SHARD_COUNT - 1U)];
    }

    std::mutex init_mutex_;
    uint32_t capacity_ = 0;
    std::unique_ptr<std::atomic<T *>[]> set_obj_;
    std::unique_ptr<std::mutex[]> lock_shards_;
};

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_SET_H
