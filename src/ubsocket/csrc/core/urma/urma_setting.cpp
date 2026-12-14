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
#include "urma_setting.h"
#include <utility>
#include "jetty/urma_jetty_types.h" /* UrmaJettyType complete definition (fwd-declared in urma_setting.h) */

namespace ock {
namespace ubs {
namespace urma {

namespace {
constexpr uint32_t DEFAULT_TX_ACK_TIMEOUT_MS = 1000;

const char *TxPlanModeToStr(TxPlanMode mode)
{
    switch (mode) {
        case TxPlanMode::THRESHOLD:
            return "threshold";
        case TxPlanMode::MERGE:
            return "merge";
        case TxPlanMode::COMPOSE:
            return "compose";
        case TxPlanMode::AUTO:
        default:
            return "auto";
    }
}

const char *FlowControlModeToStr(FlowControlMode mode)
{
    switch (mode) {
        case FlowControlMode::RX_FC:
            return "rx_fc";
        case FlowControlMode::TX_FC:
            return "tx_fc";
        case FlowControlMode::TX_RX_FC:
            return "tx_rx_fc";
        case FlowControlMode::NONE:
        default:
            return "none";
    }
}
} // namespace
#define ENV_URMA_DEV_NAME "UBS_DEV_NAME"
#define ENV_URMA_EID_IDX "UBS_DEV_EID_INDEX"
#define ENV_UBS_SUPER_POD_ID_CHECK_ENABLE "UBS_SUPER_POD_ID_CHECK_ENABLE"
#define ENV_URMA_EPOLL_HANDLE_MODE "UBS_EPOLL_MODE"
#define ENV_URMA_BUF_DIRECT_INIT_SIZE_MB "UBS_BUF_DIRECT_INIT_SIZE_MB"
#define ENV_URMA_BUF_INIT_SIZE_MB "UBS_BUF_INIT_SIZE_MB"
#define ENV_URMA_BUF_POOL_SPACE_SIZE "UBS_BUF_POOL_SPACE_SIZE"
#define ENV_UBS_BUF_SHRINK_ENABLE "UBS_BUF_SHRINK_ENABLE"
#define ENV_URMA_POLLER_COUNT "UBS_POLLER_COUNT"
#define ENV_URMA_POLL_BATCH_SIZE "UBS_POLL_BATCH_SIZE"
#define ENV_URMA_POLLER_CQ_DEPTH "UBS_POLLER_CQ_DEPTH"
#define ENV_URMA_CONNECTS_BUF_DEFAULT_KB "UBS_CONNECTS_BUF_DEFAULT_KB"
#define ENV_UBS_JFS_ERR_TIMEOUT "UBS_JFS_ERR_TIMEOUT"
#define ENV_URMA_LINK_PRIORITY "UBS_LINK_PRIORITY"
#define ENV_UBS_INLINE_DATA_THRESHOLD "UBS_INLINE_DATA_THRESHOLD"
#define ENV_URMA_WRITE_LARGE_THRESHOLD "UBS_WRITE_LARGE_THRESHOLD"
#define ENV_URMA_WRITE_SMALL_THRESHOLD "UBS_WRITE_SMALL_THRESHOLD"
#define ENV_UBS_COMPOSE_SEND_BUF_UNITS "UBS_COMPOSE_MAX_SEND_BUF_UNITS"
#define ENV_UBS_COMPOSE_LARGE_64K_UNITS "UBS_COMPOSE_MAX_LARGE_64K_UNITS"
#define ENV_UBS_TX_PLAN_MODE "UBS_TX_PLAN_MODE"
#define ENV_UBS_TX_MERGE_MAX_IOVCNT "UBS_TX_MERGE_MAX_IOVCNT"
#define ENV_URMA_RX_MAX_IN_FLIGHT "UBS_RX_MAX_IN_FLIGHT"
#define ENV_UBS_RX_QUEUE_TYPE "UBS_RX_QUEUE_TYPE"
#define ENV_URMA_JETTY_POOL_MODE "UBS_JETTY_POOL_MODE"
#define ENV_URMA_JETTY_POOL_SHARED_TX_COUNT "UBS_JETTY_POOL_SHARED_TX_COUNT"
#define ENV_URMA_JETTY_POOL_SHARED_RX_COUNT "UBS_JETTY_POOL_SHARED_RX_COUNT"
#define ENV_URMA_JETTY_POOL_SHARED_TX_DEPTH "UBS_JETTY_POOL_SHARED_TX_DEPTH"
#define ENV_UBS_FLOW_CONTROL "UBS_FLOW_CONTROL"
#define ENV_UBS_FC_RX_CREDIT_READ_WRS "UBS_FC_RX_CREDIT_READ_WRS"
#define ENV_URMA_CTRL_CHANNEL_MODE "UBS_CTRL_CHANNEL_MODE"
#define ENV_UBS_CONN_SHARED_BUF_ENABLE "UBS_CONN_SHARED_BUF_ENABLE"
#define ENV_UBS_CONN_SHARED_BUF_PAGE_COUNT "UBS_CONN_SHARED_BUF_PAGE_COUNT"
#define ENV_UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT "UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT"
#define ENV_UBS_CONN_SHARED_BUF_PAGE_SIZE "UBS_CONN_SHARED_BUF_PAGE_SIZE"
#define ENV_UBS_FC_RX_CREDIT_BYTES "UBS_FC_RX_CREDIT_BYTES"
#define ENV_UBS_FC_STAT_ENABLE "UBS_FC_STAT_ENABLE"
#define ENV_UBS_FC_TX_CREDIT_BYTES "UBS_FC_TX_CREDIT_BYTES"
#define ENV_UBS_FC_TX_CREDIT_SHARD_CHUNK "UBS_FC_TX_CREDIT_SHARD_CHUNK"
#define ENV_UBS_FC_TX_CREDIT_PER_CONN_BYTES "UBS_FC_TX_CREDIT_PER_CONN_BYTES"
#define ENV_UBS_POLLER_SPIN_US "UBS_POLLER_SPIN_US"
#define ENV_UBS_TX_ACK_TIMEOUT_MS "UBS_TX_ACK_TIMEOUT_MS"
#define ENV_UBS_TIME_PAGE_ENABLE "UBS_TIME_PAGE_ENABLE"
#define ENV_UBS_TIME_PAGE_REFRESH_US "UBS_TIME_PAGE_REFRESH_US"

std::string UrmaSetting::UBS_DEV_NAME = "";
std::string UrmaSetting::UBS_DEV_EID;
uint32_t UrmaSetting::UBS_DEV_EID_INDEX = 0;
bool UrmaSetting::UBS_SUPER_POD_ID_CHECK_ENABLE = false;

/* C++11: out-of-line definition of the constexpr member (required when ODR-used) */
constexpr uint32_t UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
constexpr int UrmaSetting::MAX_TX_IOV_CNT;
constexpr uint32_t UrmaSetting::URMA_MEDIUM_IO_MAX_SIZE;

ub_trans_mode UrmaSetting::UBS_TRANS_MODE = ub_trans_mode::RM_CTP;
uint8_t UrmaSetting::UBS_JFS_ERR_TIMEOUT = 9;
int8_t UrmaSetting::UBS_LINK_PRIORITY = UBSOCKET_LINK_PRIORITY_NOT_SET;

uint16_t UrmaSetting::UBS_POLLER_COUNT = 1;
uint16_t UrmaSetting::UBS_POLL_BATCH_COUNT = 32;
uint32_t UrmaSetting::UBS_POLLER_CQ_DEPTH = 16384;
bool UrmaSetting::UBS_POLLER_BUSY_POLLING = false;
uint32_t UrmaSetting::UBS_POLLER_SPIN_US = 0;

uint32_t UrmaSetting::UBS_BUF_POOL_SPACE_SIZE = 3;
uint16_t UrmaSetting::UBS_BUF_INIT_SIZE_MB = 64;
uint32_t UrmaSetting::UBS_BUF_DIRECT_INIT_SIZE_MB = 64;
uint64_t UrmaSetting::UBS_BAD_UBPORT_TTL = 300;
uint64_t UrmaSetting::UBS_PATH_COOLING_TTL = 300;
uint32_t UrmaSetting::UBS_KEEPALIVE_TIME = 0;
uint32_t UrmaSetting::UBS_TX_ACK_TIMEOUT_MS = DEFAULT_TX_ACK_TIMEOUT_MS;
uint32_t UrmaSetting::UBS_KEEPALIVE_INTVL = 0;
uint32_t UrmaSetting::UBS_KEEPALIVE_PROBES = 1;

BufShrinkMode UrmaSetting::UBS_BUF_SHRINK_MODE = BufShrinkMode::ENABLED;
uint32_t UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB = 64;
uint32_t UrmaSetting::UBS_INLINE_DATA_THRESHOLD =
    6144; /* inline budget in bytes (incl. block-aligned header); effective dispatch threshold = value - URMA_INLINE_MESSAGE_CTRL_COST (default 6144-32=6112) */
uint32_t UrmaSetting::UBS_WRITE_LARGE_THRESHOLD =
    64; /* large-iov batching threshold in ThresholdTxPlanBuilder; 0 = flush each large iov individually */
uint32_t UrmaSetting::UBS_WRITE_SMALL_THRESHOLD =
    16; /* small-iov merge cap in ThresholdTxPlanBuilder: an INLINE batch holds at most this many iovs */
/* compose: send_buf units (128B each) per message, 8 -> 1KB */
uint32_t UrmaSetting::UBS_COMPOSE_MAX_SEND_BUF_UNITS = 8;
/* compose: large-IO payload cap per message in 64KB units, 16 -> 1MB */
uint32_t UrmaSetting::UBS_COMPOSE_MAX_LARGE_64K_UNITS = 16;
/* send plan builder selection from UBS_TX_PLAN_MODE: threshold | merge | compose | auto */
TxPlanMode UrmaSetting::UBS_TX_PLAN_MODE = TxPlanMode::AUTO;
uint32_t UrmaSetting::UBS_TX_MERGE_MAX_IOVCNT =
    8; /* merge 模式: writev iov 个数下限, 小于则跳过 merge 回退 threshold 原始流程 */
uint32_t UrmaSetting::UBS_RX_MAX_IN_FLIGHT =
    1024; /* rx reorder window bound; must exceed max ctrl msgs per send_buf (cap/alloc_unit) or the overflow path drops events */
/* rx data slot storage from UBS_RX_QUEUE_TYPE: array | list; default list */
RxQueueType UrmaSetting::UBS_RX_QUEUE_TYPE = RxQueueType::LIST;
uint32_t UrmaSetting::UBS_CONN_SHARED_BUF_PAGE_COUNT =
    16384; /* per data jetty conn-buf page count = total send+recv pages (directions share one pool) */
uint32_t UrmaSetting::UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT =
    75; /* percentage of the conn-buf pool reserved for RX; the rest is the SEND cap */
uint32_t UrmaSetting::URMA_CONN_SHARED_BUF_PAGE_SIZE =
    2048; /* shared conn-buf page size in bytes; UBS_CONN_SHARED_BUF_PAGE_SIZE, allowed 1024/2048/4096 */
/* Flow control defaults to tx_fc: the process-level byte gate on the transmit side (READ payload
 * promised to peers via PRE_WRITE / PRE_WRITE_COMPOSE), which is the source-side bound for the
 * fan-in topology. The receive-side credit pool is opt-in (UBS_FLOW_CONTROL=rx_fc, or tx_rx_fc
 * for both ends); UBS_FLOW_CONTROL=none disables everything. The TX gate is driven by the writer
 * thread and wakes through the socket's EPOLLOUT latch, so busy_poll does not affect it (that mode
 * only auto-disables the RX pool, which needs a blocking poller to be woken). */
FlowControlMode UrmaSetting::UBS_FLOW_CONTROL = FlowControlMode::TX_FC;
/* WR side of the same credit pool: bounds outstanding READ WRs, which the byte window cannot
 * express for small packets (8MiB/128B would admit ~64K WRs). 2048 WRs leaves the process-level
 * batch floor at limit/16 = 128 WRs while staying inside the per-connection JFS depth (8K);
 * <8KB packets bind on this dimension first. */
uint32_t UrmaSetting::UBS_FC_RX_CREDIT_READ_WRS = 2048;
/* In-flight READ byte window (memory-side bound of the same credit pool). 8MiB keeps the
 * receive-side block working set bounded regardless of message size; the WR limit above
 * remains the SQ-occupancy safety net. */
uint64_t UrmaSetting::UBS_FC_RX_CREDIT_BYTES = 8ULL * 1024 * 1024;
/* Slot-park KPI counters (flowControl block in the periodic stats dump): off by default -
 * the park/resume/wake accounting only runs while enabled. */
bool UrmaSetting::UBS_FC_STAT_ENABLE = false;
/* TX byte gate default: 16MiB, twice the single-connection share below, so one busy connection
 * still leaves room for the others. Only takes effect with UBS_FLOW_CONTROL=tx_fc or tx_rx_fc;
 * 0 via env means unlimited (the TX gate stays disabled). */
uint64_t UrmaSetting::UBS_FC_TX_CREDIT_BYTES = 16ULL * 1024 * 1024;
/* Pre-borrow shard chunk in bytes: default 512KB; 0=disabled (global pool admission). */
uint64_t UrmaSetting::UBS_FC_TX_CREDIT_SHARD_CHUNK = 512 * 1024;
uint32_t UrmaSetting::UBS_FC_TX_CREDIT_IDLE_TIMEOUT_MS = 20;
/* Per-connection share: 8MiB; 0 = no cap (one connection may take the whole budget). */
uint64_t UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES = 8ULL * 1024 * 1024;
/* Cross-process time page: enabled by default (POLLER mode only), refreshed at least every
 * 1000us by the index-0 poller. */
bool UrmaSetting::UBS_TIME_PAGE_ENABLE = true;
uint32_t UrmaSetting::UBS_TIME_PAGE_REFRESH_US = 1000;
EpollHandleMode UrmaSetting::UBS_EPOLL_MODE = POLLER;
UrmaJettyType UrmaSetting::UBS_JETTY_POOL_MODE =
    JETTY_TYPE_SHARED;                                      /* env "dedicated" | "shared", RC forces dedicated */
uint32_t UrmaSetting::UBS_JETTY_POOL_SHARED_TX_COUNT = 128; /* shared pool send pJetty count */
uint32_t UrmaSetting::UBS_JETTY_POOL_SHARED_RX_COUNT = 4;   /* total shared jfr count, split across pool ctxs */
uint32_t UrmaSetting::UBS_JETTY_POOL_SHARED_TX_DEPTH = 2U * 1024U; /* shared TX (JFS) depth */
CtrlChannelMode UrmaSetting::UBS_CTRL_CHANNEL_MODE = CtrlChannelMode::ISOLATED; /* env "isolated"(default) | "shared" */
bool UrmaSetting::UBS_CONN_SHARED_BUF_ENABLE = true;

void UrmaSetting::Init() noexcept
{
    AddRules();
    auto result = LoadEnv();
    if (result != UBS_OK) {
        UBS_VLOG_ERR("initialize failed as options are invalid");
        return;
    }

    /* Observation point: after all config validation and assignment complete, print the
     * effective value of every brpc-input config item; keys are env name strings (same as
     * the validation rule table); the setenv bridge writes unconditionally (with defaults),
     * so these field values equal the effective brpc inputs */
    const std::pair<const char *, std::string> config_items[] = {
        {"UBS_CONNECTS_MODE", GlobalSetting::ConnModeToStr(GlobalSetting::UBS_CONNECTS_MODE)},
        {"UBS_CONNECTS_POLL_THREAD_NUM", std::to_string(GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM)},
        {"UBS_PROF_ENABLE", GlobalSetting::UBS_PROF_ENABLE ? "true" : "false"},
        {"UBS_PROF_MODE", GlobalSetting::UBS_PROF_MODE},
        {"UBS_PROF_DUMP_INTERVAL_MIN", std::to_string(GlobalSetting::UBS_PROF_DUMP_INTERVAL_MIN)},
        {"UBS_PROF_DUMP_FILE_PATH", GlobalSetting::UBS_PROF_DUMP_PATH},
        {ENV_UBS_JFS_ERR_TIMEOUT, std::to_string(UBS_JFS_ERR_TIMEOUT)},
        {"UBS_LINK_PRIORITY", std::to_string(UBS_LINK_PRIORITY)},
        {"UBS_DEV_NAME", UBS_DEV_NAME},
        {"UBS_DEV_EID_INDEX", std::to_string(UBS_DEV_EID_INDEX)},
        {ENV_UBS_SUPER_POD_ID_CHECK_ENABLE, UBS_SUPER_POD_ID_CHECK_ENABLE ? "true" : "false"},
        {"UBS_EPOLL_MODE", UBS_EPOLL_MODE == POLLER ? "poller" : "epoll"},
        {"UBS_TIME_PAGE_ENABLE", UBS_TIME_PAGE_ENABLE ? "true" : "false"},
        {"UBS_TIME_PAGE_REFRESH_US", std::to_string(UBS_TIME_PAGE_REFRESH_US)},
        {"UBS_POLLER_COUNT", std::to_string(UBS_POLLER_COUNT)},
        {"UBS_POLLER_CQ_DEPTH", std::to_string(UBS_POLLER_CQ_DEPTH)},
        {"UBS_POLLER_SPIN_US", std::to_string(UBS_POLLER_SPIN_US)},
        {ENV_UBS_BUF_SHRINK_ENABLE, UBS_BUF_SHRINK_MODE == BufShrinkMode::ENABLED ? "1" : "0"},
        {ENV_URMA_BUF_POOL_SPACE_SIZE, std::to_string(UBS_BUF_POOL_SPACE_SIZE)},
        {"UBS_CONNECTS_BUF_DEFAULT_KB", std::to_string(UBS_CONNECTS_BUF_DEFAULT_KB)},
        {"UBS_INLINE_DATA_THRESHOLD", std::to_string(UBS_INLINE_DATA_THRESHOLD)},
        {"UBS_DIRECT_IO_ENABLE", GlobalSetting::UBS_DIRECT_IO_ENABLE ? "true" : "false"},
        {"UBS_WRITE_LARGE_THRESHOLD", std::to_string(UBS_WRITE_LARGE_THRESHOLD)},
        {"UBS_RX_MAX_IN_FLIGHT", std::to_string(UBS_RX_MAX_IN_FLIGHT)},
        {"UBS_RX_QUEUE_TYPE", UBS_RX_QUEUE_TYPE == RxQueueType::LIST ? "list" : "array"},
        {"UBS_JETTY_POOL_MODE", UBS_JETTY_POOL_MODE == JETTY_TYPE_DEDICATED ? "dedicated" : "shared"},
        {"UBS_JETTY_POOL_SHARED_TX_COUNT", std::to_string(UBS_JETTY_POOL_SHARED_TX_COUNT)},
        {"UBS_JETTY_POOL_SHARED_RX_COUNT", std::to_string(UBS_JETTY_POOL_SHARED_RX_COUNT)},
        {"UBS_JETTY_POOL_SHARED_TX_DEPTH", std::to_string(UBS_JETTY_POOL_SHARED_TX_DEPTH)},
        {"UBS_CTRL_CHANNEL_MODE", UBS_CTRL_CHANNEL_MODE == CtrlChannelMode::ISOLATED ? "isolated" : "shared"},
        {"UBS_CONN_SHARED_BUF_ENABLE", UBS_CONN_SHARED_BUF_ENABLE ? "true" : "false"},
        {"UBS_CONN_SHARED_BUF_PAGE_COUNT", std::to_string(UBS_CONN_SHARED_BUF_PAGE_COUNT)},
        {"UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT", std::to_string(UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT)},
        {"UBS_CONN_SHARED_BUF_PAGE_SIZE", std::to_string(URMA_CONN_SHARED_BUF_PAGE_SIZE)},
        {"UBS_FLOW_CONTROL", FlowControlModeToStr(UBS_FLOW_CONTROL)},
        {"UBS_FC_RX_CREDIT_READ_WRS", std::to_string(UBS_FC_RX_CREDIT_READ_WRS)},
        {"UBS_FC_RX_CREDIT_BYTES", std::to_string(UBS_FC_RX_CREDIT_BYTES)},
        {"UBS_FC_STAT_ENABLE", UBS_FC_STAT_ENABLE ? "true" : "false"},
        {"UBS_FC_TX_CREDIT_BYTES", std::to_string(UBS_FC_TX_CREDIT_BYTES)},
        {"UBS_FC_TX_CREDIT_SHARD_CHUNK", std::to_string(UBS_FC_TX_CREDIT_SHARD_CHUNK)},
        {"UBS_FC_TX_CREDIT_PER_CONN_BYTES", std::to_string(UBS_FC_TX_CREDIT_PER_CONN_BYTES)},
    };
    for (const auto &item : config_items) {
        UBS_VLOG_DEBUG("urma config: %s=%s", item.first, item.second.c_str());
    }
}

void UrmaSetting::AddRules()
{
    /* int64 rule: name, required, min, max
     * ranges below MUST stay aligned with consumer-layer hard constraints:
     * POLLER_COUNT <=16 (UrmaAggPollerSet::VerifyOptions), CQ_DEPTH >=4096 (rule's own min)
     * mini block is fixed at 64KB and must divide the allocator block size,
     * CONNECTS_BUF <=256 KB (per-connection send/recv ring upper bound: 256KB/128B = 2048 slots,
     * x2.2 = 4506 JFS/JFR depth, staying below the 8K/32K hardware depth caps; the wire
     * buffer_offset itself allows 16bit x 128B = 8MB), and it must be a power of two:
     * non-power-of-two values are rounded down in LoadEnv instead of being rejected,
     * JFS/JFR_DEPTH upper bound is device max_xxx_depth (checked at create time). */
    Int64Rule rules_int64[] = {{ENV_URMA_EID_IDX, false, 0, 256},
                               {ENV_URMA_BUF_DIRECT_INIT_SIZE_MB, false, 1, UINT16_MAX},
                               {ENV_URMA_BUF_INIT_SIZE_MB, false, 1, UINT16_MAX},
                               {ENV_URMA_BUF_POOL_SPACE_SIZE, false, 2, 32},
                               {ENV_UBS_BUF_SHRINK_ENABLE, false, 0, 1},
                               {ENV_URMA_POLLER_COUNT, false, 1, 16},
                               {ENV_URMA_POLLER_CQ_DEPTH, false, 4096, UINT32_MAX},
                               {ENV_URMA_CONNECTS_BUF_DEFAULT_KB, false, 4, 256},
                               {ENV_UBS_JFS_ERR_TIMEOUT, false, 0, 31},
                               {ENV_URMA_LINK_PRIORITY, false, UBSOCKET_LINK_PRIORITY_NOT_SET, URMA_MAX_PRIORITY},
                               {ENV_UBS_INLINE_DATA_THRESHOLD, false, 256, 20480},
                               {ENV_URMA_WRITE_LARGE_THRESHOLD, false, 0, 1024},
                               {ENV_URMA_WRITE_SMALL_THRESHOLD, false, 1, 32},
                               {ENV_UBS_COMPOSE_SEND_BUF_UNITS, false, 1, 511},
                               {ENV_UBS_COMPOSE_LARGE_64K_UNITS, false, 4, 64},
                               {ENV_URMA_RX_MAX_IN_FLIGHT, false, 1, 32767},
                               {ENV_UBS_FC_RX_CREDIT_READ_WRS, false, 64, 8 * 1024},
                               {ENV_UBS_FC_RX_CREDIT_BYTES, false, 1024 * 1024, 1024L * 1024 * 1024},
                               {ENV_UBS_FC_STAT_ENABLE, false, 0, 1},
                               {ENV_UBS_FC_TX_CREDIT_BYTES, false, 0, 1024L * 1024 * 1024},
                               {ENV_UBS_FC_TX_CREDIT_SHARD_CHUNK, false, 0, 1024L * 1024 * 1024},
                               {ENV_UBS_FC_TX_CREDIT_PER_CONN_BYTES, false, 0, 1024L * 1024 * 1024},
                               {ENV_UBS_TX_ACK_TIMEOUT_MS, false, 0, UINT32_MAX},
                               {ENV_UBS_TX_MERGE_MAX_IOVCNT, false, 1, 65536},
                               {ENV_URMA_JETTY_POOL_SHARED_TX_COUNT, false, 1, SHARED_TX_COUNT_MAX},
                               {ENV_URMA_JETTY_POOL_SHARED_RX_COUNT, false, 4, SHARED_RX_COUNT_MAX},
                               {ENV_URMA_JETTY_POOL_SHARED_TX_DEPTH, false, 1, URMA_MAX_JFS_DEPTH},
                               {ENV_UBS_CONN_SHARED_BUF_ENABLE, false, 0, 1},
                               {ENV_URMA_POLL_BATCH_SIZE, false, 16, 256},
                               {ENV_UBS_CONN_SHARED_BUF_PAGE_COUNT, false, 1, 32768},
                               {ENV_UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT, false, 50, 95},
                               /* page size in bytes: the range only pre-filters; LoadEnv further
                                * restricts it to the power-of-two set {1024, 2048, 4096}. */
                               {ENV_UBS_CONN_SHARED_BUF_PAGE_SIZE, false, 1024, 4096},
                               {ENV_UBS_TIME_PAGE_ENABLE, false, 0, 1},
                               {ENV_UBS_TIME_PAGE_REFRESH_US, false, 1, 1000000},
                               {ENV_UBS_POLLER_SPIN_US, false, 0, 1000}};

    /* str enum rules: name, required, enum */
    StrEnumRule rules_str_enum[] = {{ENV_URMA_EPOLL_HANDLE_MODE, false, "poller|epoll"},
                                    {ENV_UBS_SUPER_POD_ID_CHECK_ENABLE, false, "true|false"},
                                    {ENV_UBS_TX_PLAN_MODE, false, "threshold|merge|compose|auto"},
                                    {ENV_URMA_JETTY_POOL_MODE, false, "dedicated|shared"},
                                    {ENV_URMA_CTRL_CHANNEL_MODE, false, "isolated|shared"},
                                    {ENV_UBS_RX_QUEUE_TYPE, false, "array|list"},
                                    {ENV_UBS_FLOW_CONTROL, false, "none|rx_fc|tx_fc|tx_rx_fc"}};

    /* str not empty rules: name, required */
    StrNotEmptyRule rules_str_not_empty[] = {{ENV_URMA_DEV_NAME, true}};

    for (auto &item : rules_int64) {
        Validator::Instance().AddNumRule(item);
    }

    for (auto &item : rules_str_enum) {
        Validator::Instance().AddStrEnumRule(item);
    }

    for (auto &item : rules_str_not_empty) {
        Validator::Instance().AddStrNotEmtpyRule(item);
    }

    UBS_SLOG_DEBUG(Validator::Instance().DumpString());
}

Result UrmaSetting::LoadEnv()
{
    int64_t int64_env_value = 0;
    std::string str_env_value;
    using GS = GlobalSetting;

    if (GS::GetEnvAndValidateNotEmpty(ENV_URMA_DEV_NAME, str_env_value, UBS_DEV_NAME)) {
        UBS_DEV_NAME = str_env_value;
    }

    if (GS::GetEnvAndValidate(ENV_URMA_EID_IDX, int64_env_value, std::to_string(UBS_DEV_EID_INDEX))) {
        UBS_DEV_EID_INDEX = static_cast<uint32_t>(int64_env_value);
    }
    UBS_SUPER_POD_ID_CHECK_ENABLE =
        GS::GetEnvAndValidate(ENV_UBS_SUPER_POD_ID_CHECK_ENABLE, str_env_value) && str_env_value == "true";

    if (GS::GetEnvAndValidate(ENV_URMA_EPOLL_HANDLE_MODE, str_env_value,
                              UBS_EPOLL_MODE == POLLER ? "poller" : "epoll")) {
        UBS_EPOLL_MODE = (str_env_value == "epoll") ? EPOLL : POLLER;
    }
    if (GS::GetEnvAndValidate(ENV_UBS_TIME_PAGE_ENABLE, int64_env_value, UBS_TIME_PAGE_ENABLE ? "1" : "0")) {
        UBS_TIME_PAGE_ENABLE = (int64_env_value != 0);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_TIME_PAGE_REFRESH_US, int64_env_value,
                              std::to_string(UBS_TIME_PAGE_REFRESH_US))) {
        UBS_TIME_PAGE_REFRESH_US = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_POLLER_COUNT, int64_env_value, std::to_string(UBS_POLLER_COUNT))) {
        UBS_POLLER_COUNT = static_cast<uint16_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_POLLER_CQ_DEPTH, int64_env_value, std::to_string(UBS_POLLER_CQ_DEPTH))) {
        UBS_POLLER_CQ_DEPTH = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_POLLER_SPIN_US, int64_env_value, std::to_string(UBS_POLLER_SPIN_US))) {
        UBS_POLLER_SPIN_US = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_CONNECTS_BUF_DEFAULT_KB, int64_env_value,
                              std::to_string(UBS_CONNECTS_BUF_DEFAULT_KB))) {
        const uint32_t raw_kb = static_cast<uint32_t>(int64_env_value);
        const uint32_t pow2_kb = Func::FloorPow2(raw_kb);
        if (pow2_kb != raw_kb) {
            UBS_VLOG_WARN("UBS_CONNECTS_BUF_DEFAULT_KB=%u is not a power of two, rounded down to %u", raw_kb, pow2_kb);
        }
        UBS_CONNECTS_BUF_DEFAULT_KB = pow2_kb;
    }
    if (GS::GetEnvAndValidate(ENV_UBS_JFS_ERR_TIMEOUT, int64_env_value, std::to_string(UBS_JFS_ERR_TIMEOUT))) {
        UBS_JFS_ERR_TIMEOUT = static_cast<uint8_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_LINK_PRIORITY, int64_env_value, std::to_string(UBS_LINK_PRIORITY))) {
        UBS_LINK_PRIORITY = static_cast<int8_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_INLINE_DATA_THRESHOLD, int64_env_value,
                              std::to_string(UBS_INLINE_DATA_THRESHOLD))) {
        UBS_INLINE_DATA_THRESHOLD = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_TX_PLAN_MODE, str_env_value, TxPlanModeToStr(UBS_TX_PLAN_MODE))) {
        /* StrEnumRule already restricts values to "threshold|merge|compose|auto"; the else branch is defensive */
        if (str_env_value == "merge") {
            UBS_TX_PLAN_MODE = TxPlanMode::MERGE;
        } else if (str_env_value == "compose") {
            UBS_TX_PLAN_MODE = TxPlanMode::COMPOSE;
        } else if (str_env_value == "auto") {
            UBS_TX_PLAN_MODE = TxPlanMode::AUTO;
        } else {
            UBS_TX_PLAN_MODE = TxPlanMode::AUTO;
        }
        UBS_VLOG_INFO("UBS_TX_PLAN_MODE=%s(%d)", str_env_value.c_str(), static_cast<int>(UBS_TX_PLAN_MODE));
    }
    if (GS::GetEnvAndValidate(ENV_URMA_WRITE_LARGE_THRESHOLD, int64_env_value,
                              std::to_string(UBS_WRITE_LARGE_THRESHOLD))) {
        UBS_WRITE_LARGE_THRESHOLD = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_WRITE_SMALL_THRESHOLD, int64_env_value,
                              std::to_string(UBS_WRITE_SMALL_THRESHOLD))) {
        UBS_WRITE_SMALL_THRESHOLD = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_COMPOSE_SEND_BUF_UNITS, int64_env_value,
                              std::to_string(UBS_COMPOSE_MAX_SEND_BUF_UNITS))) {
        UBS_COMPOSE_MAX_SEND_BUF_UNITS = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_COMPOSE_LARGE_64K_UNITS, int64_env_value,
                              std::to_string(UBS_COMPOSE_MAX_LARGE_64K_UNITS))) {
        UBS_COMPOSE_MAX_LARGE_64K_UNITS = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_TX_MERGE_MAX_IOVCNT, int64_env_value, std::to_string(UBS_TX_MERGE_MAX_IOVCNT))) {
        UBS_TX_MERGE_MAX_IOVCNT = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_RX_MAX_IN_FLIGHT, int64_env_value, std::to_string(UBS_RX_MAX_IN_FLIGHT))) {
        UBS_RX_MAX_IN_FLIGHT = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_FLOW_CONTROL, str_env_value, FlowControlModeToStr(UBS_FLOW_CONTROL))) {
        /* StrEnumRule has validated the value is "none" | "rx_fc" | "tx_fc" | "tx_rx_fc" */
        UBS_FLOW_CONTROL = (str_env_value == "rx_fc")    ? FlowControlMode::RX_FC :
                           (str_env_value == "tx_fc")    ? FlowControlMode::TX_FC :
                           (str_env_value == "tx_rx_fc") ? FlowControlMode::TX_RX_FC :
                                                           FlowControlMode::NONE;
    }
    if (GS::GetEnvAndValidate(ENV_UBS_RX_QUEUE_TYPE, str_env_value)) {
        /* StrEnumRule has validated the value is "array" or "list" */
        UBS_RX_QUEUE_TYPE = (str_env_value == "list") ? RxQueueType::LIST : RxQueueType::ARRAY;
        UBS_VLOG_INFO("UBS_RX_QUEUE_TYPE=%s", str_env_value.c_str());
    }
    if (GS::GetEnvAndValidate(ENV_UBS_FC_RX_CREDIT_READ_WRS, int64_env_value,
                              std::to_string(UBS_FC_RX_CREDIT_READ_WRS))) {
        UBS_FC_RX_CREDIT_READ_WRS = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_FC_RX_CREDIT_BYTES, int64_env_value, std::to_string(UBS_FC_RX_CREDIT_BYTES))) {
        UBS_FC_RX_CREDIT_BYTES = static_cast<uint64_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_FC_STAT_ENABLE, int64_env_value, UBS_FC_STAT_ENABLE ? "1" : "0")) {
        UBS_FC_STAT_ENABLE = (int64_env_value == 1);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_BUF_INIT_SIZE_MB, int64_env_value, std::to_string(UBS_BUF_INIT_SIZE_MB))) {
        UBS_BUF_INIT_SIZE_MB = static_cast<uint16_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_FC_TX_CREDIT_BYTES, int64_env_value, std::to_string(UBS_FC_TX_CREDIT_BYTES))) {
        UBS_FC_TX_CREDIT_BYTES = static_cast<uint64_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_FC_TX_CREDIT_SHARD_CHUNK, int64_env_value, std::to_string(UBS_FC_TX_CREDIT_SHARD_CHUNK))) {
        UBS_FC_TX_CREDIT_SHARD_CHUNK = static_cast<uint64_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_FC_TX_CREDIT_PER_CONN_BYTES, int64_env_value,
                              std::to_string(UBS_FC_TX_CREDIT_PER_CONN_BYTES))) {
        UBS_FC_TX_CREDIT_PER_CONN_BYTES = static_cast<uint64_t>(int64_env_value);
    }
    UBS_TX_ACK_TIMEOUT_MS = GS::GetEnvAndValidate(ENV_UBS_TX_ACK_TIMEOUT_MS, int64_env_value,
                                                 std::to_string(DEFAULT_TX_ACK_TIMEOUT_MS)) ?
                                static_cast<uint32_t>(int64_env_value) :
                                DEFAULT_TX_ACK_TIMEOUT_MS;
    if (GS::GetEnvAndValidate(ENV_URMA_BUF_DIRECT_INIT_SIZE_MB, int64_env_value,
                              std::to_string(UBS_BUF_DIRECT_INIT_SIZE_MB))) {
        UBS_BUF_DIRECT_INIT_SIZE_MB = static_cast<uint16_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_BUF_POOL_SPACE_SIZE, int64_env_value, std::to_string(UBS_BUF_POOL_SPACE_SIZE))) {
        UBS_BUF_POOL_SPACE_SIZE = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_BUF_SHRINK_ENABLE, int64_env_value,
                              UBS_BUF_SHRINK_MODE == BufShrinkMode::ENABLED ? "1" : "0")) {
        /* 1/enable = ENABLED (default), 0/disable = DISABLED */
        UBS_BUF_SHRINK_MODE = (int64_env_value == 0) ? BufShrinkMode::DISABLED : BufShrinkMode::ENABLED;
    }
    if (UBS_TX_PLAN_MODE == TxPlanMode::COMPOSE || UBS_TX_PLAN_MODE == TxPlanMode::AUTO) {
        UBS_VLOG_INFO("UBS_COMPOSE_MAX_SEND_BUF_UNITS=%u, UBS_COMPOSE_MAX_LARGE_64K_UNITS=%u",
                      UBS_COMPOSE_MAX_SEND_BUF_UNITS, UBS_COMPOSE_MAX_LARGE_64K_UNITS);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_JETTY_POOL_SHARED_TX_COUNT, int64_env_value,
                              std::to_string(UBS_JETTY_POOL_SHARED_TX_COUNT))) {
        UBS_JETTY_POOL_SHARED_TX_COUNT = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_JETTY_POOL_MODE, str_env_value,
                              UBS_JETTY_POOL_MODE == JETTY_TYPE_DEDICATED ? "dedicated" : "shared")) {
        /* StrEnumRule has validated the value is "dedicated" or "shared" */
        UBS_JETTY_POOL_MODE = (str_env_value == "shared") ? JETTY_TYPE_SHARED : JETTY_TYPE_DEDICATED;
    }
    if (GS::GetEnvAndValidate(ENV_URMA_JETTY_POOL_SHARED_RX_COUNT, int64_env_value,
                              std::to_string(UBS_JETTY_POOL_SHARED_RX_COUNT))) {
        UBS_JETTY_POOL_SHARED_RX_COUNT = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_JETTY_POOL_SHARED_TX_DEPTH, int64_env_value)) {
        UBS_JETTY_POOL_SHARED_TX_DEPTH = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_CTRL_CHANNEL_MODE, str_env_value,
                              UBS_CTRL_CHANNEL_MODE == CtrlChannelMode::ISOLATED ? "isolated" : "shared")) {
        /* StrEnumRule has validated the value is "isolated" or "shared" */
        UBS_CTRL_CHANNEL_MODE = (str_env_value == "isolated") ? CtrlChannelMode::ISOLATED : CtrlChannelMode::SHARED;
    }
    if (GS::GetEnvAndValidate(ENV_UBS_CONN_SHARED_BUF_ENABLE, int64_env_value,
                              UBS_CONN_SHARED_BUF_ENABLE ? "1" : "0")) {
        UBS_CONN_SHARED_BUF_ENABLE = (int64_env_value != 0);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_CONN_SHARED_BUF_PAGE_COUNT, int64_env_value,
                              std::to_string(UBS_CONN_SHARED_BUF_PAGE_COUNT))) {
        UBS_CONN_SHARED_BUF_PAGE_COUNT = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT, int64_env_value,
                              std::to_string(UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT))) {
        UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_CONN_SHARED_BUF_PAGE_SIZE, int64_env_value,
                              std::to_string(URMA_CONN_SHARED_BUF_PAGE_SIZE))) {
        const auto page_size = static_cast<uint32_t>(int64_env_value);
        if (page_size == 1024U || page_size == 2048U || page_size == 4096U) {
            URMA_CONN_SHARED_BUF_PAGE_SIZE = page_size;
        } else {
            UBS_VLOG_ERR("Invalid UBS_CONN_SHARED_BUF_PAGE_SIZE=%u (allowed 1024/2048/4096), keep default %u",
                         page_size, URMA_CONN_SHARED_BUF_PAGE_SIZE);
        }
    }
    if (UBS_CONN_SHARED_BUF_ENABLE && UBS_INLINE_DATA_THRESHOLD > URMA_CONN_SHARED_BUF_PAGE_SIZE) {
        UBS_VLOG_INFO("UBS_INLINE_DATA_THRESHOLD=%u exceeds UBS_CONN_SHARED_BUF_PAGE_SIZE=%u while "
                      "UBS_CONN_SHARED_BUF_ENABLE=1, clamped to %u",
                      UBS_INLINE_DATA_THRESHOLD, URMA_CONN_SHARED_BUF_PAGE_SIZE, URMA_CONN_SHARED_BUF_PAGE_SIZE);
        UBS_INLINE_DATA_THRESHOLD = URMA_CONN_SHARED_BUF_PAGE_SIZE;
    }
    if (GS::GetEnvAndValidate(ENV_URMA_POLL_BATCH_SIZE, int64_env_value, std::to_string(UBS_POLL_BATCH_COUNT))) {
        UBS_POLL_BATCH_COUNT = static_cast<uint32_t>(int64_env_value);
    }
    return UBS_OK;
}
} // namespace urma
} // namespace ubs
} // namespace ock