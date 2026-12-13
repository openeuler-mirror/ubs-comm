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
#include <sys/resource.h>

#include "urma_target_jetty_table.h"

#include "core/urma/urma_setting.h"

namespace ock {
namespace ubs {
namespace urma {

UrmaTargetJettyTable::UrmaTargetJettyTable() noexcept
{
    uint32_t expected = ENTRY_CAPACITY_HARD_LIMIT;
    struct rlimit rl{};
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < ENTRY_CAPACITY_HARD_LIMIT) {
        expected = static_cast<uint32_t>(rl.rlim_cur);
    }

    for (auto &shard : shards_) {
        shard.rwlock = LockRegistry::RW_LOCK_OPS.create();
        shard.map.reserve(expected / SHARD_COUNT + 1);
    }
}

Result UrmaTargetJettyTable::AcquireOrImport(const UrmaTargetJettyKey &key, urma_target_jetty_t *&tjetty) noexcept
{
    if (UNLIKELY(key.ctx == nullptr || key.jetty_id.id == 0)) {
        UBS_SLOG_ERR("UrmaTargetJettyTable: invalid acquire key, ctx or jetty id empty");
        return UBS_INVALID_PARAM;
    }

    /*
     * step1: read-lock lookup; a hit returns the cached entry directly, so the read-mostly
     * path takes only the read lock and scales across cores.
     */
    auto &shard = ShardOf(key);
    {
        ReadLocker guard(shard.rwlock);
        auto it = shard.map.find(key);
        if (LIKELY(it != shard.map.end())) {
            tjetty = it->second;
            return UBS_OK;
        }
    }

    /*
     * step2: miss — build the remote jetty descriptor from the key and import it outside any
     * lock. The urma api call is slow, holding a lock here would stall hits on this shard.
     */
    urma_rjetty_t remote_jetty{};
    remote_jetty.type = URMA_JETTY;
    remote_jetty.trans_mode = UrmaTransModeOf(UrmaSetting::UBS_TRANS_MODE);
    remote_jetty.jetty_id = key.jetty_id;
    remote_jetty.tp_type = UrmaTpTypeOf(UrmaSetting::UBS_TRANS_MODE);
    if (key.token != 0) {
        remote_jetty.flag.bs.token_policy = URMA_TOKEN_POLICY_PLAIN_TEXT;
    }

    urma_token_t raw_token{key.token};
    errno = 0;
    auto imported = UrmaApi::urma_import_jetty(key.ctx, &remote_jetty, &raw_token);
    if (UNLIKELY(imported == nullptr)) {
        UBS_SLOG_ERR("UrmaTargetJettyTable: import jetty failed, errno "
                     << UrmaErrnoConverter::ConvertErrno(errno, UrmaApiGroup::UAG_RESOURCE));
        return UBS_ERROR;
    }

    /*
     * step3: write-lock insert with double-check — another thread may have imported and
     * inserted the same key while we were in step2. Winner inserts and returns its import;
     * the race loser keeps the cached entry and un-imports its own copy outside the lock.
     */
    urma_target_jetty_t *to_unimport = nullptr;
    {
        WriteLocker guard(shard.rwlock);
        auto res = shard.map.emplace(key, imported);
        if (LIKELY(res.second)) {
            tjetty = imported;
            return UBS_OK;
        }
        /* Loser of the race: keep the cached entry, drop our own import. */
        tjetty = res.first->second;
        to_unimport = imported;
    }
    UrmaApi::urma_unimport_jetty(to_unimport);
    return UBS_OK;
}

void UrmaTargetJettyTable::RemoveAndUnimport(const UrmaTargetJettyKey &key) noexcept
{
    auto &shard = ShardOf(key);
    urma_target_jetty_t *tjetty = nullptr;
    {
        /* erase under the write lock, the slow un-import runs outside so hits on this shard
         * are not stalled by the urma api call (same pattern as the AcquireOrImport race loser) */
        WriteLocker guard(shard.rwlock);
        auto it = shard.map.find(key);
        if (it == shard.map.end()) {
            return;
        }
        tjetty = it->second;
        shard.map.erase(it);
    }
    UrmaApi::urma_unimport_jetty(tjetty);
}

void UrmaTargetJettyTable::RemoveAndUnimportAll() noexcept
{
    for (auto &shard : shards_) {
        WriteLocker guard(shard.rwlock);
        for (auto &entry : shard.map) {
            UrmaApi::urma_unimport_jetty(entry.second);
        }
        shard.map.clear();
    }
}
} // namespace urma
} // namespace ubs
} // namespace ock
