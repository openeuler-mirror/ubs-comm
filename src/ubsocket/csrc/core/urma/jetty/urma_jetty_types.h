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
#ifndef UBS_COMM_URMA_JETTY_TYPES_H
#define UBS_COMM_URMA_JETTY_TYPES_H

#include "common/ubsocket_common_includes.h"
#include "core/urma/urma_context_pool.h"
#include "core/urma/urma_poller_agg.h"
#include "core/urma/urma_wrapper.h"

namespace ock {
namespace ubs {
namespace urma {

class IntermediateBufPool;

/*
 * Role of a remote receive jetty imported by the shared conn-buf mode: buffered payloads land
 * on the data jetty, zero-payload control messages (ACK/CLOSE/SHUTDOWN/KEEP_ALIVE) land on the
 * ctrl jetty. Dedicated jetties ignore the role.
 */
enum class UrmaJettyRole : uint8_t {
    DATA = 0,
    CTRL = 1,
};
enum UrmaJettyType : uint8_t {
    JETTY_TYPE_DEDICATED = 0, /* maps to one physical jetty */
    JETTY_TYPE_SHARED,        /* dynamic using physical jetty(s) */

    JETTY_TYPE_COUNT
};

class UrmaAbstractJetty;
class UrmaDedicatedJetty;
class UrmaSharedJetty;
class UrmaAbstractJettyPool;
class UrmaDedicatedJettyPool;
class UrmaSharedJettyPool;
class UrmaJettyPoolHouseKeeper;

using UrmaAbstractJettyPtr = Ref<UrmaAbstractJetty>;
using UrmaDedicatedJettyPtr = Ref<UrmaDedicatedJetty>;
using UrmaSharedJettyPtr = Ref<UrmaSharedJetty>;
using UrmaAbstractJettyPoolPtr = Ref<UrmaAbstractJettyPool>;
using UrmaDedicatedJettyPoolPtr = Ref<UrmaDedicatedJettyPool>;
using UrmaSharedJettyPoolPtr = Ref<UrmaSharedJettyPool>;
using UrmaJettyPoolHouseKeeperPtr = Ref<UrmaJettyPoolHouseKeeper>;

constexpr uint32_t SHARED_TX_COUNT_MAX = 1024;
constexpr uint32_t SHARED_RX_COUNT_MAX = 64;

struct UrmaJettyPoolOptions {
    UrmaJettyType pool_type = JETTY_TYPE_DEDICATED; /* pool type */
    uint16_t init_jetty_count = 2;                  /* init jetty count */
    uint16_t max_jetty_count = 2;                   /* max jetty count */
    uint32_t shared_rx_count = 4;
    uint32_t jfs_depth = 256;                  /* queue depth of jfs */
    uint32_t jfr_depth = 256;                  /* queue depth of jfr */
    UrmaContextPoolPtr context_pool = nullptr; /* urma context */
    /* poller set to reuse the per-context jfc from; required by the shared pool, which never
     * creates jfc(s) of its own. Forward-declared to avoid the poller_agg include cycle */
    UrmaAggPollerSetPtr poller_set = nullptr;
    /* Global shared conn-buf arena owner; required by the shared pool when the shared
     * conn-buf mode is active, unused by the dedicated pool. */
    IntermediateBufPool *conn_buf_pool = nullptr;
};

/*
 * Per-call options of GetJetty: the trans mode and tp type are negotiated per connection
 * (client and server may hold different UBS_TRANS_MODE), so they are passed on every call
 * instead of being fixed at pool init time.
 */
struct UrmaJettyOptions {
    urma_transport_mode_t transport_mode = URMA_TM_RM; /* trans mode of the connection */
    urma_tp_type_t tp_type = URMA_CTP;                 /* rtp/ctp/utp of the connection */
    uint8_t link_priority = UINT8_MAX;                 /* jfs priority (SL), UINT8_MAX = not set */
    /* the connection's local socket fd; the shared pool hashes it to pin the connection onto one
     * send pJetty, the dedicated pool ignores it */
    uint32_t local_fd = 0;
    uint32_t jfs_depth = 0;
    uint32_t jfr_depth = 0;
};
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_JETTY_TYPES_H
