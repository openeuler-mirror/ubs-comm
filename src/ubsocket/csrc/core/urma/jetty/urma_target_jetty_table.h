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
#ifndef UBS_COMM_URMA_TARGET_JETTY_TABLE_H
#define UBS_COMM_URMA_TARGET_JETTY_TABLE_H

#include <unordered_map>

#include "common/ubsocket_leaky_singleton.h"
#include "common/ubsocket_lock.h"
#include "core/urma/urma_wrapper.h"

namespace ock {
namespace ubs {
namespace urma {

/* shard number of the lock array; prime 17 so hash % spreads over every bit of the mixed key hash */
constexpr size_t SHARD_COUNT = 17;
/* Ceiling for the initial hash bucket reservation. */
constexpr uint32_t ENTRY_CAPACITY_HARD_LIMIT = 65536;

/*
 * Identity of one imported target jetty. A urma_target_jetty_t depends only on these fields
 * (the importing context and the peer jetty it points to), not on the local jetty or the
 * socket that requested the import, so entries can be shared by every connection to the
 * same peer jetty inside one context.
 */
struct UrmaTargetJettyKey {
    urma_context_t *ctx = nullptr; /* context the import belongs to */
    urma_jetty_id_t jetty_id{};    /* raw jetty id of the peer jetty */
    uint32_t token = 0;            /* token of the peer jfr */

    ALWAYS_INLINE bool operator==(const UrmaTargetJettyKey &rhs) const noexcept
    {
        return ctx == rhs.ctx && token == rhs.token && jetty_id.uasid == rhs.jetty_id.uasid &&
               jetty_id.id == rhs.jetty_id.id && jetty_id.eid.in6.subnet_prefix == rhs.jetty_id.eid.in6.subnet_prefix &&
               jetty_id.eid.in6.interface_id == rhs.jetty_id.eid.in6.interface_id;
    }

    struct Hash {
        /* One round of SplitMix64, mixed with a salt per field so the 16B eid does not collapse. */
        ALWAYS_INLINE static size_t Mix64(uint64_t value) noexcept
        {
            value += 0x9E3779B97F4A7C15ULL;
            value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ULL;
            value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;
            return value ^ value >> 31;
        }

        ALWAYS_INLINE static size_t HashJettyId(const urma_jetty_id_t &id) noexcept
        {
            return Mix64(id.eid.in6.subnet_prefix) ^ (Mix64(id.eid.in6.interface_id) << 1) ^
                   Mix64(static_cast<uint64_t>(id.uasid) << 32 | id.id);
        }

        ALWAYS_INLINE size_t operator()(const UrmaTargetJettyKey &key) const noexcept
        {
            return HashJettyId(key.jetty_id) ^ Mix64(reinterpret_cast<uint64_t>(key.ctx)) ^ (Mix64(key.token) << 2);
        }
    };
};

/**
 * @brief Global cache of imported target jetties, keyed by the import identity
 *
 * Locking: the table is read-mostly (hits far outnumber inserts/erases), so every shard is
 * guarded by a LockRegistry rw lock — hits take only the read lock and scale across cores;
 * the write lock is taken for insert/erase only. The urma_import_jetty call is slow, so it
 * always runs outside any lock; concurrent misses on the same key are reconciled by a
 * double-check after the import.
 */
class UrmaTargetJettyTable : LeakySingleton<UrmaTargetJettyTable> {
    friend class LeakySingleton<UrmaTargetJettyTable>;

public:
    ALWAYS_INLINE static UrmaTargetJettyTable &Instance() noexcept
    {
        return LeakySingleton<UrmaTargetJettyTable>::Instance();
    }

    /**
     * @brief Get a target jetty for the given key, importing and inserting it on first miss
     *
     * Lookup first; on a miss the jetty is imported from the peer (outside any lock), inserted
     * into the table, and returned. Later callers with the same key get the cached entry.
     *
     * @param key     [in] import identity
     * @param tjetty  [out] the target jetty, valid until it is removed-and-unimported or the
     *                      table is uninitialized
     *
     * @return UBS_OK if got, UBS_INVALID_PARAM if key fields are empty, UBS_ERROR if the import
     * failed
     */
    Result AcquireOrImport(const UrmaTargetJettyKey &key, urma_target_jetty_t *&tjetty) noexcept;

    /**
     * @brief Remove the entry for the given key and un-import its target jetty
     *
     * The reverse of AcquireOrImport: used when the peer jetty becomes unreachable (link down /
     * peer destroyed). The caller has to guarantee no local socket to that peer is still using
     * the target jetty.
     */
    void RemoveAndUnimport(const UrmaTargetJettyKey &key) noexcept;

    /**
     * @brief Remove every entry and un-import every target jetty
     *
     * Called on backend shutdown, after all sockets and pollers are torn down.
     */
    void RemoveAndUnimportAll() noexcept;

private:
    struct Shard {
        u_rw_lock_t *rwlock = nullptr; /* LockRegistry rw lock: hits read, insert/erase write */
        std::unordered_map<UrmaTargetJettyKey, urma_target_jetty_t *, UrmaTargetJettyKey::Hash> map;
    };

    UrmaTargetJettyTable() noexcept;
    ~UrmaTargetJettyTable() = default;

    UrmaTargetJettyTable(const UrmaTargetJettyTable &) = delete;
    UrmaTargetJettyTable &operator=(const UrmaTargetJettyTable &) = delete;

    ALWAYS_INLINE Shard &ShardOf(const UrmaTargetJettyKey &key) noexcept
    {
        return shards_[UrmaTargetJettyKey::Hash{}(key) % SHARD_COUNT];
    }

    Shard shards_[SHARD_COUNT];
};
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_TARGET_JETTY_TABLE_H
