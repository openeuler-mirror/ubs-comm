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

#ifndef UBS_COMM_URMA_CONTEXT_POOL_H
#define UBS_COMM_URMA_CONTEXT_POOL_H

#include <sys/stat.h>
#include <array>
#include "urma_setting.h"
#include "urma_socket_types.h"
#include "urma_jetty_path_pool.h"
#include "urma_wrapper.h"

namespace ock {
namespace ubs {
namespace urma {
class UrmaContextPool;
using UrmaContextPoolPtr = Ref<UrmaContextPool>;

struct PathSelectStats {
    uint32_t skipped_by_mask{0};
};

class UrmaContextPool : public Referable {
public:
    UrmaContextPool() = default;
    ~UrmaContextPool() override = default;

    /**
     * @brief Auto find the dev name and eid index
     *
     * @return 0 if successful
     */
    Result AutoAddEidIndex(bool bondingDevice = true) noexcept;

    /**
     * @brief Add one eid index with dev name for creating context
     * 
     * @param devName      [in] name of device 
     * @param eidIndex    [in] index of eid
     * 
     * @return UBS_OK if no duplicated existed and inserted, 
     * UBS_ERROR return if already existed or already initialized
     */
    Result AddEidIndex(const std::string &devName, uint32_t eidIndex) noexcept;

    /**
     * @brief Clear all eid with index
     */
    void ClearEidIndex() noexcept;

    /**
     * @brief Initialize the context with dev name and eid index added by @see AddEidIndex()
     * 
     * @return UBS_OK if successful
     */
    Result Init() noexcept;

    /**
     * @brief Clear all created context
     */
    void UnInit() noexcept;

    /**
     * @brief Get context by dev name and eid index
     * 
     * @param devName      [in] name of device
     * @param eidIndex     [in] index of eid
     * @param ctx          [out] context got
     * @return UBS_OK if got, UBS_ERROR is not found
     * 
     */
    Result GetContext(const std::string &devName, uint32_t eidIndex, UrmaContextPtr &ctx) noexcept;

    /**
     * @brief Get all contexts
     */
    std::map<std::pair<std::string, uint32_t>, UrmaContextPtr> Contexts() noexcept;

    /**
     * @brief Get sorted contexts (same-chip first, then different-chip)
     */
    std::vector<UrmaContextPtr> SortedContexts() noexcept;

    int32_t PhysicalCpuId() const noexcept
    {
        return physical_cpu_id_;
    }

    uint32_t SuperPodId() const noexcept
    {
        return super_pod_id_;
    }

    /**
     * @brief Select within the plane negotiated from client/server CPU ids; never cross that plane
     */
    UrmaContextPtr SelectPath(uint8_t peer_path_cooling_mask, int32_t client_physical_cpu_id, int32_t *selected_path_id,
                              int32_t *local_active_index = nullptr, PathSelectStats *stats = nullptr) noexcept;

    /**
     * @brief Get the context bound to a logical active_index, nullptr when the slot is empty
     */
    UrmaContextPtr ContextByActiveIndex(int32_t active_index) noexcept;

    /**
     * @brief Resolve a path id to its (local, target) active_index pair in the client frame.
     * Server uses target_index as its own port, client uses local_index. Returns false on bad id.
     */
    bool PathIndices(int32_t path_id, int32_t *local_index, int32_t *target_index) noexcept;

private:
    void InitSortedContexts() noexcept;

    void InitPathSlots() noexcept;

    static int32_t ParseChipFromDevName(const std::string &dev_name) noexcept;

    static uint32_t ParseSuperPodIdFromEid(const urma_eid_t &eid) noexcept;

    void InitCpuInfo() noexcept;

private:
    std::mutex mutex_;            /* mutex for protect all members */
    bool inited_ = false;         /* init flag */
    uint32_t super_pod_id_ = 0;
    int16_t logic_cpu_id_ = 0;    /* which logic cpu this process running on */
    int16_t physical_cpu_id_ = 0; /* which physical cpu this process running on */
    int16_t numa_node_id_ = 0;    /* which numa node this process running on */
    std::map<std::pair<std::string, uint32_t>, UrmaContextPtr> contexts_; /* eidIndex to context map */
    std::vector<UrmaContextPtr> sorted_contexts_;                         /* sorted contexts */
    /* logical slot -> context, indexed by active_index; empty slots stay nullptr */
    std::array<UrmaContextPtr, URMA_MAX_ACTIVE_INDEX> contexts_by_index_{};
    uint64_t select_point_same_{0};
    uint64_t select_point_cross_{0};
    const bool SKIP_PRIMARY_EID = true; /* skip primary eid */
};
using UrmaContextPoolPtr = Ref<UrmaContextPool>;

ALWAYS_INLINE Result UrmaContextPool::AutoAddEidIndex(bool bondingDevice) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (inited_) {
        UBS_VLOG_ERR("Add eid index is NOT allowed after context pool initialized");
        return UBS_ERROR;
    }

    UrmaDevice::Init();

    auto &devices = UrmaDevice::AllDevices();

    if (devices.empty()) {
        UBS_VLOG_ERR("No ub device found");
        return UBS_ERROR;
    }

    UBS_VLOG_DEBUG("There are %d devices found", devices.size());

    for (auto &iter : devices) {
        auto &dev_name = iter.first;
        /* case 1: skip non bonding device */
        if (bondingDevice && dev_name.find("bonding") == std::string::npos) {
            continue;
        }

        /* case 2: skip bonding device */
        if (!bondingDevice && dev_name.find("bonding") != std::string::npos) {
            continue;
        }

        UBS_VLOG_TRACE("found device (%s)", dev_name.c_str());
        auto &device = iter.second;
        if (UNLIKELY(device == nullptr)) {
            UBS_VLOG_ERR("Un-reachable path, device is null");
            continue;
        }

        auto &eid_list = device->EidList();
        for (auto &item : eid_list) {
            UBS_VLOG_TRACE("adding device(%s) with eid index(%d)", dev_name.c_str(), item.eid_index);

            if (contexts_.find(std::make_pair(dev_name, item.eid_index)) != contexts_.end()) {
                UBS_VLOG_DEBUG("Eid index already exists");
                return UBS_ERROR;
            }

            /* insert an empty context */
            contexts_[std::make_pair(dev_name, item.eid_index)] = nullptr;
        }
    }

    UBS_VLOG_TRACE("Total added items count(%d)", contexts_.size());

    return UBS_OK;
}

ALWAYS_INLINE Result UrmaContextPool::AddEidIndex(const std::string &devName, uint32_t eidIndex) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (inited_) {
        UBS_VLOG_ERR("Add eid index is NOT allowed after context pool initialized");
        return UBS_ERROR;
    }

    /* insert an empty context */
    if (contexts_.find(std::make_pair(devName, eidIndex)) != contexts_.end()) {
        UBS_VLOG_DEBUG("Eid index already exists with dev name");
        return UBS_ERROR;
    }

    contexts_[std::make_pair(devName, eidIndex)] = nullptr;
    return UBS_OK;
}

ALWAYS_INLINE void UrmaContextPool::ClearEidIndex() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    contexts_.clear();
}

ALWAYS_INLINE Result UrmaContextPool::Init() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (inited_) {
        UBS_VLOG_DEBUG("UrmaContextPool already initialized");
        return UBS_OK;
    }

    bool parsedSuperPodId = false;
    for (auto &iter : contexts_) {
        /* skip the context that already created */
        if (iter.second != nullptr) {
            UBS_VLOG_TRACE("context for device name(%s) eid index(%d) already created", iter.first.first.c_str(),
                           iter.first.second);
            continue;
        }

        /* create context */
        auto result = UrmaContext::CreateContext(iter.first.first, iter.first.second, iter.second);
        if (result != UBS_OK) {
            UBS_VLOG_ERR("Create urma context failed with dev name: %s, eid index: %d", iter.first.first.c_str(),
                         iter.first.second);
            /* fail the init when any CreateContext fails: AddEidIndex entry failure means an
             * invalid dev/eid config; AutoAddEidIndex entries are enumerated from the device
             * and a failure is unexpected. Contexts already created will be released in UnInitInner() */
            return result;
        }

        if (!parsedSuperPodId) {
            super_pod_id_ = ParseSuperPodIdFromEid(iter.second->EidInfo().eid);
            parsedSuperPodId = true;
        }

        UBS_VLOG_TRACE("created context for device name(%s) eid index(%d) context id(%d)", iter.first.first.c_str(),
                       iter.first.second, iter.second->Id());
    }
    InitCpuInfo();
    InitSortedContexts();
    InitPathSlots();
    inited_ = true;
    UBS_VLOG_TRACE("initialized, context size(%d)", contexts_.size());
    return UBS_OK;
}

ALWAYS_INLINE void UrmaContextPool::UnInit() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!inited_) {
        UBS_VLOG_DEBUG("UrmaContextPool is NOT initialized");
        return;
    }
    sorted_contexts_.clear();
    contexts_by_index_.fill(nullptr);
    contexts_.clear();
    super_pod_id_ = 0;
    inited_ = false;
}

ALWAYS_INLINE void UrmaContextPool::InitSortedContexts() noexcept
{
    const std::string my_preferred_udma_device_name = "udmac" + std::to_string(physical_cpu_id_);
    UBS_VLOG_TRACE(
        "preferred device prefix(%s), context pool size(%d),  physical_cpu id(%d), logic_cpu id(%d), numa_node id(%d)",
        my_preferred_udma_device_name.c_str(), contexts_.size(), physical_cpu_id_, logic_cpu_id_, numa_node_id_);
    std::vector<UrmaContextPtr> candidate_on_same_chip;
    std::vector<UrmaContextPtr> candidateOnDifferentChip;
    candidate_on_same_chip.reserve(contexts_.size());
    candidateOnDifferentChip.reserve(contexts_.size());

    uint32_t first_eid_index = UINT32_MAX;
    for (auto &item : contexts_) {
        const auto dev_name = item.first.first;
        const auto eid_index = item.first.second;
        /* skip the first one */
        if (SKIP_PRIMARY_EID && UrmaSetting::UBS_DEV_NAME.empty() && first_eid_index == UINT32_MAX) {
            UBS_VLOG_TRACE("Skip primary eid, dev name (%s) eid (%d)", dev_name.c_str(), eid_index);
            first_eid_index = eid_index;
            continue;
        }

        /* skip the same eid index for other devices */
        if (first_eid_index == eid_index) {
            UBS_VLOG_TRACE("Skip primary eid, dev name (%s) eid (%d)", dev_name.c_str(), eid_index);
            continue;
        }

        /* Keep bad ports in the enumeration used by the jetty pool and poller. */
        if (item.second == nullptr) {
            UBS_VLOG_TRACE("Skip null context, dev name (%s) eid (%d)", dev_name.c_str(), eid_index);
            continue;
        }
        if (item.second->IsBadPort()) {
            UBS_VLOG_TRACE("Keep bad port to preserve pairing index, dev name (%s) eid (%d)", dev_name.c_str(),
                           eid_index);
        }

        /* add to candidate */
        if (item.first.first.find(my_preferred_udma_device_name) == std::string::npos) {
            item.second->SetAffinity(false);
            candidateOnDifferentChip.emplace_back(item.second);
            UBS_VLOG_TRACE("Added dev(%s) eid_idx(%d) into different chip candidate list", dev_name.c_str(), eid_index);
        } else {
            item.second->SetAffinity(true);
            candidate_on_same_chip.emplace_back(item.second);
            UBS_VLOG_TRACE("Added dev(%s) eid_idx(%d) into same chip candidate list", dev_name.c_str(), eid_index);
        }
    }
    const uint64_t select_point = candidate_on_same_chip.empty() ? 0 : numa_node_id_ % candidate_on_same_chip.size();
    select_point_same_ = select_point;
    select_point_cross_ = select_point;
    sorted_contexts_.swap(candidate_on_same_chip);
    sorted_contexts_.insert(sorted_contexts_.end(), candidateOnDifferentChip.begin(), candidateOnDifferentChip.end());
}

ALWAYS_INLINE Result UrmaContextPool::GetContext(const std::string &devName, uint32_t eidIndex,
                                                 UrmaContextPtr &ctx) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_DEBUG("UrmaContextPool not initialized");
        return UBS_ERROR;
    }

    auto iter = contexts_.find(std::make_pair(devName, eidIndex));
    if (iter != contexts_.end()) {
        ctx = iter->second;
        return UBS_OK;
    }

    return UBS_ERROR;
}

ALWAYS_INLINE std::map<std::pair<std::string, uint32_t>, UrmaContextPtr> UrmaContextPool::Contexts() noexcept
{
    std::lock_guard<std::mutex> guard(mutex_);
    return contexts_;
}

ALWAYS_INLINE std::vector<UrmaContextPtr> UrmaContextPool::SortedContexts() noexcept
{
    std::lock_guard<std::mutex> guard(mutex_);
    return sorted_contexts_;
}

ALWAYS_INLINE void UrmaContextPool::InitCpuInfo() noexcept
{
    /* step1: get logic cpu id that this thread running with */
    std::string path = "/proc/self/stat";
    std::ifstream fs_logic_pid(path);
    if (!fs_logic_pid.is_open()) {
        UBS_VLOG_INFO("Failed to get my chip id as open file (%s) failed", path.c_str());
        return;
    }

    /* read the content into line string */
    std::string line;
    std::getline(fs_logic_pid, line);

    /* read field one by one */
    std::istringstream iss(line);
    std::string tmp;

    /* the 38 field is the last logic cpu id that scheduled */
    for (int i = 0; i <= 38; ++i) {
        iss >> tmp;
    }
    logic_cpu_id_ = std::atoi(tmp.c_str());

    UBS_VLOG_TRACE("this thread running on logic cpu id(%d)", logic_cpu_id_);

    /* step2: get physical socket id by logic cpu id */
    path = "/sys/devices/system/cpu/cpu" + std::to_string(logic_cpu_id_) + "/topology/physical_package_id";
    std::ifstream fs_chip(path);
    if (!fs_chip.is_open()) {
        UBS_VLOG_INFO("Failed to get my chip id as open file (%s) failed", path.c_str());
        return;
    }
    fs_chip >> physical_cpu_id_;
    fs_chip.close();
    UBS_VLOG_TRACE("this thread running on physical cpu id(%d)", physical_cpu_id_);

    /* step3: get numa node id by logic cpu id (sysfs: /sys/devices/system/node/nodeK/cpuN) */
    for (int16_t node = 0; node < 64; ++node) { /* 64 is enough for most servers */
        std::string nodeCpuPath =
            "/sys/devices/system/node/node" + std::to_string(node) + "/cpu" + std::to_string(logic_cpu_id_);
        struct stat st;
        if (stat(nodeCpuPath.c_str(), &st) == 0) {
            numa_node_id_ = node;
            break;
        }
    }
    UBS_VLOG_TRACE("this thread running on numa node id(%d)", numa_node_id_);
}

inline UrmaContextPtr UrmaContextPool::SelectPath(uint8_t peer_path_cooling_mask, int32_t client_physical_cpu_id,
                                                  int32_t *selected_path_id, int32_t *local_active_index,
                                                  PathSelectStats *stats) noexcept
{
    if (selected_path_id != nullptr) {
        *selected_path_id = 0;
    }
    if (local_active_index != nullptr) {
        *local_active_index = -1;
    }
    if (stats != nullptr) {
        stats->skipped_by_mask = 0;
    }

    uint32_t skipped_by_mask = 0;
    std::lock_guard<std::mutex> guard(mutex_);
    uint8_t order[URMA_MAX_PATH_NUM] = {};
    uint8_t tier[URMA_MAX_PATH_NUM] = {};
    const uint32_t tier_count =
        UrmaJettyPathPool::BuildActiveOrder(client_physical_cpu_id, physical_cpu_id_, order, tier);
    const bool cpu_valid = tier_count != 0;
    if (!cpu_valid) {
        UBS_VLOG_WARN("path select: role=server result=no_candidate reason=unknown_cpu_affinity "
                      "client_cpu=%d server_cpu=%d",
                      client_physical_cpu_id, physical_cpu_id_);
        return nullptr;
    }

    uint8_t allowed_mask = 0;
    for (uint32_t i = 0; i < URMA_MAX_PATH_NUM; ++i) {
        if (order[i] != 0 && order[i] <= URMA_MAX_PATH_NUM) {
            allowed_mask = static_cast<uint8_t>(allowed_mask | static_cast<uint8_t>(1U << (order[i] - 1)));
        }
    }
    const uint8_t relevant_peer_mask = static_cast<uint8_t>(peer_path_cooling_mask & allowed_mask);
    for (uint32_t current_tier = 0; current_tier < tier_count; ++current_tier) {
        uint8_t candidate_paths[URMA_MAX_PATH_NUM] = {};
        int32_t candidate_indices[URMA_MAX_PATH_NUM] = {};
        UrmaContextPtr candidate_contexts[URMA_MAX_PATH_NUM];
        uint32_t candidate_count = 0;
        uint8_t candidate_mask = 0;
        for (uint32_t i = 0; i < URMA_MAX_PATH_NUM; ++i) {
            const uint8_t path_id = order[i];
            if (path_id == 0 || path_id > URMA_MAX_PATH_NUM || tier[i] != current_tier) {
                continue;
            }
            if ((relevant_peer_mask & static_cast<uint8_t>(1U << (path_id - 1))) != 0) {
                ++skipped_by_mask;
                continue;
            }
            int32_t active_index = -1;
            if (!UrmaJettyPathPool::PathIndices(path_id, nullptr, &active_index)) {
                continue;
            }
            if (active_index < 0 || active_index >= static_cast<int32_t>(URMA_MAX_ACTIVE_INDEX)) {
                continue;
            }
            UrmaContextPtr ctx = contexts_by_index_[active_index];
            if (ctx == nullptr) {
                continue;
            }
            candidate_paths[candidate_count] = path_id;
            candidate_indices[candidate_count] = active_index;
            candidate_contexts[candidate_count] = ctx;
            candidate_mask = static_cast<uint8_t>(candidate_mask | static_cast<uint8_t>(1U << (path_id - 1)));
            ++candidate_count;
        }
        if (candidate_count == 0) {
            continue;
        }

        const bool same_plane = client_physical_cpu_id == physical_cpu_id_;
        uint64_t &select_point = same_plane ? select_point_same_ : select_point_cross_;
        const uint64_t rr = select_point++;
        const uint32_t pos = static_cast<uint32_t>(rr % candidate_count);
        if (selected_path_id != nullptr) {
            *selected_path_id = candidate_paths[pos];
        }
        if (local_active_index != nullptr) {
            *local_active_index = candidate_indices[pos];
        }
        if (stats != nullptr) {
            stats->skipped_by_mask = skipped_by_mask;
        }
        char selected_path[URMA_PATH_TEXT_SIZE];
        char candidates[URMA_PATH_LIST_TEXT_SIZE];
        char cooled_paths[URMA_PATH_LIST_TEXT_SIZE];
        UrmaJettyPathPool::FormatPath(candidate_paths[pos], selected_path, sizeof(selected_path));
        UrmaJettyPathPool::FormatPathList(candidate_mask, candidates, sizeof(candidates));
        UrmaJettyPathPool::FormatPathList(relevant_peer_mask, cooled_paths, sizeof(cooled_paths));
        const char *affinity = current_tier == 0 ? "yes" : "no";
        const auto &server_eid = candidate_contexts[pos]->EidInfo().eid;
        UBS_VLOG_DEBUG("path select: role=server result=ok %s client_cpu=%d server_cpu=%d "
                       "server_eid=" EID_FMT " affinity=%s candidates=[%s] cooled_paths=[%s]",
                       selected_path, client_physical_cpu_id, physical_cpu_id_,
                       EID_ARGS(server_eid), affinity, candidates, cooled_paths);
        return candidate_contexts[pos];
    }
    if (stats != nullptr) {
        stats->skipped_by_mask = skipped_by_mask;
    }
    char cooled_paths[URMA_PATH_LIST_TEXT_SIZE];
    UrmaJettyPathPool::FormatPathList(relevant_peer_mask, cooled_paths, sizeof(cooled_paths));
    const char *reason = skipped_by_mask == URMA_MAX_PATH_NUM / 2 ? "all_paths_cooled" : "no_usable_local_context";
    UBS_VLOG_WARN("path select: role=server result=no_candidate reason=%s client_cpu=%d server_cpu=%d "
                  "cooled_paths=[%s]",
                  reason, client_physical_cpu_id, physical_cpu_id_, cooled_paths);
    return nullptr;
}

ALWAYS_INLINE UrmaContextPtr UrmaContextPool::ContextByActiveIndex(int32_t active_index) noexcept
{
    std::lock_guard<std::mutex> guard(mutex_);
    if (active_index < 0 || active_index >= static_cast<int32_t>(URMA_MAX_ACTIVE_INDEX)) {
        return nullptr;
    }
    return contexts_by_index_[active_index];
}

ALWAYS_INLINE bool UrmaContextPool::PathIndices(int32_t path_id, int32_t *local_index, int32_t *target_index) noexcept
{
    return UrmaJettyPathPool::PathIndices(path_id, local_index, target_index);
}

ALWAYS_INLINE int32_t UrmaContextPool::ParseChipFromDevName(const std::string &dev_name) noexcept
{
    /* udmac<N> -> chip N+1 (1-based); other names yield -1 and get a logical chip instead. */
    size_t pos = dev_name.find("udmac");
    if (pos == std::string::npos) {
        return -1;
    }
    pos += 5; /* length of "udmac" */
    if (pos >= dev_name.size() || dev_name[pos] < '0' || dev_name[pos] > '9') {
        return -1;
    }
    return std::atoi(dev_name.c_str() + pos) + 1;
}

// This EID layout for SuperPod ID applies only to A5 AI computing scenarios.
// General-purpose computing scenarios do not use this layout.
ALWAYS_INLINE uint32_t UrmaContextPool::ParseSuperPodIdFromEid(const urma_eid_t &eid) noexcept
{
    if (!UrmaSetting::UBS_SUPER_POD_ID_CHECK_ENABLE) {
        return 0;
    }

    // EID bit 0 is the least significant bit of the last byte in network order.
    // EID bits 3-7 map to SuperPod ID bits 0-4, and EID bits 88-91 map to ID bits 5-8.
    const uint32_t lowBits = (eid.raw[15] >> 3U) & 0x1FU;
    const uint32_t highBits = eid.raw[4] & 0x0FU;
    return (highBits << 5U) | lowBits;
}

ALWAYS_INLINE void UrmaContextPool::InitPathSlots() noexcept
{
    contexts_by_index_.fill(nullptr);

    /* Group live contexts by chip (udmac<N> gives the real chip, other devices get a logical
     * chip in first-seen order). Slots inside a chip follow eid_index ascending, which matches
     * the (dev_name, eid_index) ordering of contexts_. No physical port calibration is done. */
    std::map<int32_t, std::vector<UrmaContextPtr>> by_chip;
    std::map<std::string, int32_t> logical_chip_by_dev;
    int32_t next_logical_chip = 1;
    uint32_t first_eid_index = UINT32_MAX;

    for (auto &item : contexts_) {
        const std::string &dev_name = item.first.first;
        const uint32_t eid_index = item.first.second;
        if (SKIP_PRIMARY_EID && UrmaSetting::UBS_DEV_NAME.empty() && first_eid_index == UINT32_MAX) {
            first_eid_index = eid_index;
            continue;
        }
        if (first_eid_index == eid_index) {
            continue;
        }
        if (item.second == nullptr) {
            continue;
        }

        int32_t chip = ParseChipFromDevName(dev_name);
        if (chip < 0) {
            auto it = logical_chip_by_dev.find(dev_name);
            if (it == logical_chip_by_dev.end()) {
                chip = next_logical_chip++;
                logical_chip_by_dev[dev_name] = chip;
                UBS_VLOG_WARN("topo path slot: dev(%s) has no udmac prefix, assign logical chip(%d)",
                              dev_name.c_str(), chip);
            } else {
                chip = it->second;
            }
        }
        by_chip[chip].push_back(item.second);
    }

    for (auto &kv : by_chip) {
        const int32_t chip = kv.first;
        auto &list = kv.second;
        for (size_t s = 0; s < list.size() && s < URMA_ACTIVE_PORT_PER_DIE; ++s) {
            const uint32_t slot = URMA_ACTIVE_PORT_MIN + static_cast<uint32_t>(s);
            const int32_t ai = UrmaJettyPathPool::ActiveIndex(static_cast<uint32_t>(chip), slot);
            if (ai < 0 || ai >= static_cast<int32_t>(URMA_MAX_ACTIVE_INDEX)) {
                continue;
            }
            contexts_by_index_[ai] = list[s];
            UBS_VLOG_DEBUG("topo path slot map: chip(%d) slot(%u) active(%d) ctx(%d)", chip, slot, ai, list[s]->Id());
        }
    }
}
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_CONTEXT_POOL_H
