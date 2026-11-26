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

#include "urma_jetty_path_pool.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <unordered_map>

namespace ock {
namespace ubs {
namespace urma {
namespace {

/* One fixed logical link in the client frame. */
class UrmaJettyPath {
public:
    using Table = std::array<UrmaJettyPath, URMA_MAX_PATH_NUM>;

    static const Table &GetTable() noexcept;
    static uint32_t BuildOrder(const Table &table, int32_t client_physical_cpu_id,
                               int32_t server_physical_cpu_id, uint8_t (&order)[URMA_MAX_PATH_NUM],
                               uint8_t (&tier)[URMA_MAX_PATH_NUM]) noexcept;

    int32_t local_index{-1};  /* active_index of the client port */
    int32_t target_index{-1}; /* active_index of the server port */
    uint8_t path_id{0};       /* 1..URMA_MAX_PATH_NUM */
    uint8_t plane{URMA_PATH_PLANE_SAME};
    uint8_t src_die{0}; /* client IODIE, 0-based */
    uint8_t dst_die{0}; /* server IODIE, 0-based */
    uint8_t port{URMA_ACTIVE_PORT_MIN};

private:
    static void BuildTable(Table &table) noexcept;
};

void UrmaJettyPath::BuildTable(Table &table) noexcept
{
    for (uint32_t src_die = 0; src_die < URMA_IODIE_NUM; ++src_die) {
        for (uint32_t dst_die = 0; dst_die < URMA_IODIE_NUM; ++dst_die) {
            for (uint32_t port = URMA_ACTIVE_PORT_MIN; port <= URMA_ACTIVE_PORT_MAX; ++port) {
                const uint32_t path_id = (src_die ^ dst_die) * URMA_FAILOVER_LINK_NUM +
                                         src_die * URMA_ACTIVE_PORT_PER_DIE + (port - URMA_ACTIVE_PORT_MIN) + 1;
                UrmaJettyPath &entry = table[path_id - 1];
                entry.path_id = static_cast<uint8_t>(path_id);
                entry.plane = (src_die == dst_die) ? URMA_PATH_PLANE_SAME : URMA_PATH_PLANE_CROSS;
                entry.src_die = static_cast<uint8_t>(src_die);
                entry.dst_die = static_cast<uint8_t>(dst_die);
                entry.port = static_cast<uint8_t>(port);
                entry.local_index = UrmaJettyPathPool::ActiveIndex(src_die + 1, port);
                entry.target_index = UrmaJettyPathPool::ActiveIndex(dst_die + 1, port);
            }
        }
    }
}

const UrmaJettyPath::Table &UrmaJettyPath::GetTable() noexcept
{
    static const Table table = [] {
        Table paths{};
        BuildTable(paths);
        return paths;
    }();
    return table;
}

uint32_t UrmaJettyPath::BuildOrder(const Table &table, int32_t client_physical_cpu_id,
                                   int32_t server_physical_cpu_id, uint8_t (&order)[URMA_MAX_PATH_NUM],
                                   uint8_t (&tier)[URMA_MAX_PATH_NUM]) noexcept
{
    if (client_physical_cpu_id < 0 || server_physical_cpu_id < 0 ||
        client_physical_cpu_id >= static_cast<int32_t>(URMA_IODIE_NUM) ||
        server_physical_cpu_id >= static_cast<int32_t>(URMA_IODIE_NUM)) {
        return 0;
    }

    const uint8_t required_plane =
        client_physical_cpu_id == server_physical_cpu_id ? URMA_PATH_PLANE_SAME : URMA_PATH_PLANE_CROSS;
    uint32_t pos = 0;
    for (uint32_t current_tier = 0; current_tier < 2; ++current_tier) {
        for (uint32_t i = 0; i < URMA_MAX_PATH_NUM; ++i) {
            const UrmaJettyPath &entry = table[i];
            if (entry.plane != required_plane) {
                continue; /* hard plane filter: never fall back to the other four paths */
            }
            const bool affinity = entry.src_die == client_physical_cpu_id &&
                                  entry.dst_die == server_physical_cpu_id;
            if (affinity != (current_tier == 0)) {
                continue;
            }
            order[pos] = entry.path_id;
            tier[pos] = static_cast<uint8_t>(current_tier);
            ++pos;
        }
    }
    return 2;
}

uint32_t NowSeconds() noexcept
{
    const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(elapsed).count()) + 1U;
}

void FormatIpv4(uint32_t dst_ip, char (&text)[16]) noexcept
{
    std::snprintf(text, sizeof(text), "%u.%u.%u.%u", (dst_ip >> 24) & 0xffU, (dst_ip >> 16) & 0xffU,
                  (dst_ip >> 8) & 0xffU, dst_ip & 0xffU);
}

bool ValidPeerPath(uint32_t dst_ip, int32_t path_id) noexcept
{
    return dst_ip != 0 && path_id > 0 && path_id <= static_cast<int32_t>(URMA_MAX_PATH_NUM);
}

/* Direct-indexed cooling state for all paths to one destination. */
class UrmaJettyPathFastTable {
public:
    void Mark(uint32_t path_id, uint8_t status, uint32_t now) noexcept
    {
        cooling_since_sec_[path_id] = now;
        status_[path_id] = status;
    }

    uint8_t CooledMask(uint32_t dst_ip, uint32_t now) noexcept
    {
        uint8_t mask = 0;
        for (uint32_t path_id = 1; path_id <= URMA_MAX_PATH_NUM; ++path_id) {
            if (cooling_since_sec_[path_id] == 0) {
                continue;
            }
            if (Expired(cooling_since_sec_[path_id], now)) {
                LogRecovered(dst_ip, path_id, status_[path_id]);
                Clear(path_id);
                continue;
            }
            mask = static_cast<uint8_t>(mask | static_cast<uint8_t>(1U << (path_id - 1)));
        }
        return mask;
    }

    bool IsPathCooling(uint32_t dst_ip, uint32_t path_id, uint32_t now) noexcept
    {
        if (cooling_since_sec_[path_id] == 0) {
            return false;
        }
        if (Expired(cooling_since_sec_[path_id], now)) {
            LogRecovered(dst_ip, path_id, status_[path_id]);
            Clear(path_id);
            return false;
        }
        return true;
    }

    void PurgeExpired(uint32_t dst_ip, uint32_t now) noexcept
    {
        for (uint32_t path_id = 1; path_id <= URMA_MAX_PATH_NUM; ++path_id) {
            if (cooling_since_sec_[path_id] != 0 && Expired(cooling_since_sec_[path_id], now)) {
                LogRecovered(dst_ip, path_id, status_[path_id]);
                Clear(path_id);
            }
        }
    }

    bool Empty() const noexcept
    {
        for (uint32_t path_id = 1; path_id <= URMA_MAX_PATH_NUM; ++path_id) {
            if (cooling_since_sec_[path_id] != 0) {
                return false;
            }
        }
        return true;
    }

private:
    static bool Expired(uint32_t cooling_since_sec, uint32_t now) noexcept;
    static void LogRecovered(uint32_t dst_ip, uint32_t path_id, uint8_t status) noexcept;

    void Clear(uint32_t path_id) noexcept
    {
        cooling_since_sec_[path_id] = 0;
        status_[path_id] = 0;
    }

    std::array<uint32_t, URMA_MAX_PATH_NUM + 1> cooling_since_sec_{};
    std::array<uint8_t, URMA_MAX_PATH_NUM + 1> status_{};
};

bool UrmaJettyPathFastTable::Expired(uint32_t cooling_since_sec, uint32_t now) noexcept
{
    return static_cast<uint64_t>(now - cooling_since_sec) >= UrmaSetting::UBS_PATH_COOLING_TTL;
}

void UrmaJettyPathFastTable::LogRecovered(uint32_t dst_ip, uint32_t path_id, uint8_t status) noexcept
{
    char ip_text[16];
    char path_text[URMA_PATH_TEXT_SIZE];
    FormatIpv4(dst_ip, ip_text);
    UrmaJettyPathPool::FormatPath(static_cast<int32_t>(path_id), path_text, sizeof(path_text));
    UBS_VLOG_DEBUG("path recovered: role=client dst_ip=%s %s last_status=%u", ip_text, path_text,
                   static_cast<unsigned>(status));
}

using PeerMap = std::unordered_map<uint32_t, UrmaJettyPathFastTable>;
struct Shard {
    std::mutex mtx;
    PeerMap entries;
};
struct State {
    std::array<Shard, 16> shards{};
    std::atomic<size_t> peer_count{0};
    std::atomic<uint32_t> last_full_warn_sec{0};
};

constexpr size_t MAX_PEERS = 65536;
constexpr uint32_t SHARD_COUNT = 16;
constexpr uint32_t FULL_WARN_INTERVAL_SEC = 10;

State &Global() noexcept
{
    static State state;
    return state;
}

bool ReservePeer(State &state) noexcept
{
    size_t count = state.peer_count.load(std::memory_order_acquire);
    while (count < MAX_PEERS) {
        if (state.peer_count.compare_exchange_weak(count, count + 1, std::memory_order_acq_rel)) {
            return true;
        }
    }
    return false;
}

void EraseIfEmpty(State &state, Shard &shard, PeerMap::iterator it) noexcept
{
    if (!it->second.Empty()) {
        return;
    }
    shard.entries.erase(it);
    state.peer_count.fetch_sub(1, std::memory_order_release);
}

void PurgeExpired(State &state, uint32_t now) noexcept
{
    for (Shard &shard : state.shards) {
        std::lock_guard<std::mutex> guard(shard.mtx);
        for (auto it = shard.entries.begin(); it != shard.entries.end();) {
            it->second.PurgeExpired(it->first, now);
            if (it->second.Empty()) {
                it = shard.entries.erase(it);
                state.peer_count.fetch_sub(1, std::memory_order_release);
            } else {
                ++it;
            }
        }
    }
}

void WarnFull(State &state, uint32_t dst_ip, int32_t path_id, uint32_t now) noexcept
{
    uint32_t last = state.last_full_warn_sec.load(std::memory_order_acquire);
    if (last != 0 && now - last < FULL_WARN_INTERVAL_SEC) {
        return;
    }
    if (state.last_full_warn_sec.compare_exchange_strong(last, now, std::memory_order_acq_rel)) {
        char ip_text[16];
        char path_text[URMA_PATH_TEXT_SIZE];
        FormatIpv4(dst_ip, ip_text);
        UrmaJettyPathPool::FormatPath(path_id, path_text, sizeof(path_text));
        UBS_VLOG_WARN("path cooling dropped: health table full, dst_ip=%s %s capacity=%u", ip_text, path_text,
                      static_cast<unsigned>(MAX_PEERS));
    }
}

void FormatEid(const urma_eid_t *eid, char (&text)[URMA_EID_STR_LEN + 1]) noexcept
{
    if (eid == nullptr) {
        std::snprintf(text, sizeof(text), "unknown");
        return;
    }
    std::snprintf(text, sizeof(text), EID_FMT, EID_ARGS((*eid)));
}

} // namespace

int32_t UrmaJettyPathPool::FindPathId(int32_t local_index, int32_t target_index) noexcept
{
    constexpr int32_t base = 2;
    constexpr int32_t port_num = static_cast<int32_t>(URMA_PORT_NUM);
    const int32_t local_base = local_index - base;
    const int32_t target_base = target_index - base;
    if (local_base < 0 || target_base < 0) {
        return -1;
    }
    const int32_t src_die = local_base / port_num;
    const int32_t dst_die = target_base / port_num;
    const int32_t src_port = local_base % port_num;
    const int32_t dst_port = target_base % port_num;
    if (src_die >= static_cast<int32_t>(URMA_IODIE_NUM) || dst_die >= static_cast<int32_t>(URMA_IODIE_NUM) ||
        src_port != dst_port || src_port < static_cast<int32_t>(URMA_ACTIVE_PORT_MIN) ||
        src_port > static_cast<int32_t>(URMA_ACTIVE_PORT_MAX)) {
        return -1;
    }
    return (src_die ^ dst_die) * static_cast<int32_t>(URMA_FAILOVER_LINK_NUM) +
           src_die * static_cast<int32_t>(URMA_ACTIVE_PORT_PER_DIE) +
           (src_port - static_cast<int32_t>(URMA_ACTIVE_PORT_MIN)) + 1;
}

uint32_t UrmaJettyPathPool::BuildActiveOrder(int32_t client_physical_cpu_id, int32_t server_physical_cpu_id,
                                             uint8_t (&order)[URMA_MAX_PATH_NUM],
                                             uint8_t (&tier)[URMA_MAX_PATH_NUM]) noexcept
{
    return UrmaJettyPath::BuildOrder(UrmaJettyPath::GetTable(), client_physical_cpu_id,
                                     server_physical_cpu_id, order, tier);
}

bool UrmaJettyPathPool::PathIndices(int32_t path_id, int32_t *local_index, int32_t *target_index) noexcept
{
    if (path_id < 1 || path_id > static_cast<int32_t>(URMA_MAX_PATH_NUM)) {
        return false;
    }
    const UrmaJettyPath &entry = UrmaJettyPath::GetTable()[path_id - 1];
    if (local_index != nullptr) {
        *local_index = entry.local_index;
    }
    if (target_index != nullptr) {
        *target_index = entry.target_index;
    }
    return true;
}

void UrmaJettyPathPool::FormatPath(int32_t path_id, char *text, size_t text_size) noexcept
{
    if (text == nullptr || text_size == 0) {
        return;
    }
    if (path_id <= 0 || path_id > static_cast<int32_t>(URMA_MAX_PATH_NUM)) {
        std::snprintf(text, text_size, "path=invalid");
        return;
    }
    FormatPathList(static_cast<uint8_t>(1U << (path_id - 1)), text, text_size);
}

void UrmaJettyPathPool::FormatPathList(uint8_t path_mask, char *text, size_t text_size) noexcept
{
    if (text == nullptr || text_size == 0) {
        return;
    }
    if (path_mask == 0) {
        std::snprintf(text, text_size, "none");
        return;
    }

    const UrmaJettyPath::Table &table = UrmaJettyPath::GetTable();
    size_t used = 0;
    text[0] = '\0';
    for (uint32_t path_id = 1; path_id <= URMA_MAX_PATH_NUM; ++path_id) {
        if ((path_mask & static_cast<uint8_t>(1U << (path_id - 1))) == 0) {
            continue;
        }
        const UrmaJettyPath &entry = table[path_id - 1];
        const int written = std::snprintf(text + used, text_size - used,
                                          "%spath=%u(client_index=%d,server_index=%d)", used == 0 ? "" : ",",
                                          static_cast<uint32_t>(path_id), entry.local_index, entry.target_index);
        if (written < 0 || static_cast<size_t>(written) >= text_size - used) {
            text[text_size - 1] = '\0';
            return;
        }
        used += static_cast<size_t>(written);
    }
}

void UrmaJettyPathPool::LogPathCoolingHandshake(int fd, uint32_t dst_ip, uint8_t path_cooling_mask) noexcept
{
    char ip_text[16];
    char path_text[URMA_PATH_LIST_TEXT_SIZE];
    FormatIpv4(dst_ip, ip_text);
    FormatPathList(path_cooling_mask, path_text, sizeof(path_text));
    UBS_VLOG_DEBUG("path cooling handshake: role=client fd=%d dst_ip=%s cooled_paths=[%s]", fd, ip_text, path_text);
}

void UrmaJettyPathPool::MarkPathCooling(uint32_t dst_ip, int32_t path_id, uint8_t status,
                                        const urma_eid_t *client_eid) noexcept
{
    if (!ValidPeerPath(dst_ip, path_id)) {
        return;
    }

    State &state = Global();
    const uint32_t now = NowSeconds();
    Shard &shard = state.shards[dst_ip % SHARD_COUNT];
    std::unique_lock<std::mutex> lock(shard.mtx);
    auto it = shard.entries.find(dst_ip);
    if (it == shard.entries.end() && state.peer_count.load(std::memory_order_acquire) >= MAX_PEERS) {
        lock.unlock();
        PurgeExpired(state, now);
        lock.lock();
        it = shard.entries.find(dst_ip);
    }
    if (it == shard.entries.end()) {
        if (!ReservePeer(state)) {
            WarnFull(state, dst_ip, path_id, now);
            return;
        }
        it = shard.entries.emplace(dst_ip, UrmaJettyPathFastTable{}).first;
    }

    it->second.Mark(static_cast<uint32_t>(path_id), status, now);
    char ip_text[16];
    char path_text[URMA_PATH_TEXT_SIZE];
    char client_eid_text[URMA_EID_STR_LEN + 1];
    FormatIpv4(dst_ip, ip_text);
    FormatPath(path_id, path_text, sizeof(path_text));
    FormatEid(client_eid, client_eid_text);
    UBS_VLOG_WARN("path cooled: role=client dst_ip=%s %s client_eid=%s status=%u ttl=%lus", ip_text, path_text,
                  client_eid_text, static_cast<unsigned>(status),
                  static_cast<unsigned long>(UrmaSetting::UBS_PATH_COOLING_TTL));
}

uint8_t UrmaJettyPathPool::CooledMask(uint32_t dst_ip) noexcept
{
    if (dst_ip == 0) {
        return 0;
    }

    State &state = Global();
    const uint32_t now = NowSeconds();
    Shard &shard = state.shards[dst_ip % SHARD_COUNT];
    std::lock_guard<std::mutex> guard(shard.mtx);
    auto it = shard.entries.find(dst_ip);
    if (it == shard.entries.end()) {
        return 0;
    }

    const uint8_t mask = it->second.CooledMask(dst_ip, now);
    EraseIfEmpty(state, shard, it);
    return mask;
}

bool UrmaJettyPathPool::IsPathCooling(uint32_t dst_ip, int32_t path_id) noexcept
{
    if (!ValidPeerPath(dst_ip, path_id)) {
        return false;
    }

    State &state = Global();
    const uint32_t now = NowSeconds();
    Shard &shard = state.shards[dst_ip % SHARD_COUNT];
    std::lock_guard<std::mutex> guard(shard.mtx);
    auto it = shard.entries.find(dst_ip);
    if (it == shard.entries.end()) {
        return false;
    }

    const bool cooling = it->second.IsPathCooling(dst_ip, static_cast<uint32_t>(path_id), now);
    if (!cooling) {
        EraseIfEmpty(state, shard, it);
    }
    return cooling;
}

} // namespace urma
} // namespace ubs
} // namespace ock
