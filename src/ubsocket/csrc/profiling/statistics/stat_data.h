/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 *
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef UBS_COMM_STAT_DATA_H
#define UBS_COMM_STAT_DATA_H

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ock {
namespace ubs {

constexpr size_t CLI_IPV6_SIZE = 46;
constexpr size_t CLI_EID_SIZE = 16;

enum StatPoolField : uint8_t {
    STAT_POOL_RESERVED_BYTES,
    STAT_POOL_MINI_TOTAL_BLOCKS,
    STAT_POOL_MINI_GLOBAL_FREE_BLOCKS,
    STAT_POOL_DIRECT_TOTAL_BYTES,
    STAT_POOL_DIRECT_FREE_BYTES,
    STAT_POOL_MINI_FAILURES,
    STAT_POOL_DIRECT_FAILURES,
    STAT_POOL_FIELD_COUNT,
};

constexpr uint32_t STAT_DATA_HEADER_SIZE = 145;
constexpr uint32_t STAT_DATA_ENTRY_SIZE = 158;

// The CLI and exporter use the same fixed little-endian response layout.
struct __attribute__((packed)) StatDataHeader {
    char magic[4] = {'U', 'S', 'T', '2'};
    uint32_t socket_num = 0;
    uint32_t pid = 0;
    uint64_t process_start_ticks = 0;
    uint64_t sample_time = 0;
    uint64_t re_tx_count = 0;
    uint8_t mini_block_valid = 0;
    uint32_t mini_block_size = 0;
    uint64_t pool_valid = 0;
    uint64_t pool[STAT_POOL_FIELD_COUNT] = {};
    uint32_t total_conn = 0;
    uint32_t active_conn = 0;
    uint64_t send_bytes = 0;
    uint64_t recv_bytes = 0;
    uint64_t send_packets = 0;
    uint64_t recv_packets = 0;

    bool ValidSize(uint32_t size) const;
};

enum StatState : uint8_t {
    STAT_OTHER,
    STAT_ESTABLISHED,
    STAT_SHUTDOWN,
    STAT_BROKEN,
    STAT_CLOSED,
    STAT_RESET
};
enum StatMetadata : uint8_t {
    STAT_CONN = 1,
    STAT_LOCAL_EID = 2,
    STAT_REMOTE_EID = 4,
    STAT_IP = 8,
    STAT_RING = 16
};
enum StatClose : uint8_t {
    STAT_RD = 1,
    STAT_WR = 2,
    STAT_PEER_WR = 4,
    STAT_PEER_CLOSED = 8,
    STAT_PEER_RESET = 16
};

struct __attribute__((packed)) StatDataEntry {
    int32_t socket_id;
    uint64_t conn_id;
    bool is_client;
    uint8_t state;
    uint8_t close_directions;
    uint8_t metadata;
    char remote_ip[CLI_IPV6_SIZE];
    uint8_t local_eid[CLI_EID_SIZE];
    uint8_t remote_eid[CLI_EID_SIZE];
    uint64_t send_packets;
    uint64_t recv_packets;
    uint64_t send_bytes;
    uint64_t recv_bytes;
    uint64_t large_tx;
    uint64_t large_rx;
    uint64_t ring_capacity;
    uint64_t ring_available;
};

static_assert(sizeof(StatDataHeader) == STAT_DATA_HEADER_SIZE && sizeof(StatDataEntry) == STAT_DATA_ENTRY_SIZE,
              "stat response layout");

inline bool StatDataHeader::ValidSize(uint32_t size) const
{
    return std::memcmp(magic, "UST2", sizeof(magic)) == 0 &&
           sizeof(StatDataHeader) + uint64_t{socket_num} * sizeof(StatDataEntry) == size;
}

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_STAT_DATA_H
