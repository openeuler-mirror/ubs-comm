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

#ifndef UBS_COMM_URMA_JETTY_PATH_POOL_H
#define UBS_COMM_URMA_JETTY_PATH_POOL_H

#include <cstddef>
#include <cstdint>

#include "urma_setting.h"

namespace ock {
namespace ubs {
namespace urma {

/* Two IODIEs per node, two active ports per IODIE, ports 4/5 are the active ones. */
constexpr uint32_t URMA_IODIE_NUM = 2;
constexpr uint32_t URMA_ACTIVE_PORT_PER_DIE = 2;
constexpr uint32_t URMA_ACTIVE_PORT_MIN = 4;
constexpr uint32_t URMA_ACTIVE_PORT_MAX = 5;
constexpr uint32_t URMA_PORT_NUM = 9;
constexpr uint32_t URMA_MAX_PATH_NUM = 8;
constexpr uint32_t URMA_FAILOVER_LINK_NUM = 4;
constexpr uint32_t URMA_MAX_ACTIVE_INDEX = 20;
constexpr uint32_t URMA_PATH_TEXT_SIZE = 64;
constexpr uint32_t URMA_PATH_LIST_TEXT_SIZE = 512;

constexpr uint8_t URMA_PATH_PLANE_SAME = 0;
constexpr uint8_t URMA_PATH_PLANE_CROSS = 1;

/* The only public interface for logical jetty paths and client-side path cooling. */
class UrmaJettyPathPool {
public:
    /*
     * active_index = (chip - 1) * URMA_PORT_NUM + port + 2, chip is 1-based.
     * chip 1 gives 6/7, chip 2 gives 15/16.
     */
    static constexpr int32_t ActiveIndex(uint32_t chip, uint32_t port) noexcept
    {
        return static_cast<int32_t>((chip - 1) * URMA_PORT_NUM + port + 2);
    }

    /* Map an active_index pair to its path id, or -1 when the pair is not one of the 8 links. */
    static int32_t FindPathId(int32_t local_index, int32_t target_index) noexcept;

    /* Fill paths in affinity tier order for exactly the plane selected by the two CPU ids. */
    static uint32_t BuildActiveOrder(int32_t client_physical_cpu_id, int32_t server_physical_cpu_id,
                                     uint8_t (&order)[URMA_MAX_PATH_NUM],
                                     uint8_t (&tier)[URMA_MAX_PATH_NUM]) noexcept;

    /* Resolve a path id to its client/server active_index pair. Returns false on a bad id. */
    static bool PathIndices(int32_t path_id, int32_t *local_index, int32_t *target_index) noexcept;

    static void FormatPath(int32_t path_id, char *text, size_t text_size) noexcept;
    static void FormatPathList(uint8_t path_mask, char *text, size_t text_size) noexcept;

    static void LogPathCoolingHandshake(int fd, uint32_t dst_ip, uint8_t path_cooling_mask) noexcept;
    static void MarkPathCooling(uint32_t dst_ip, int32_t path_id, uint8_t status,
                                const urma_eid_t *client_eid = nullptr) noexcept;
    static uint8_t CooledMask(uint32_t dst_ip) noexcept;
    static bool IsPathCooling(uint32_t dst_ip, int32_t path_id) noexcept;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_JETTY_PATH_POOL_H
