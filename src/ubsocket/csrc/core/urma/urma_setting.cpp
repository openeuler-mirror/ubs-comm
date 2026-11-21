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
#include "jetty/urma_jetty_types.h" /* UrmaJettyType complete definition (fwd-declared in urma_setting.h) */
#include "urma_setting.h"
#include <utility>

namespace ock {
namespace ubs {
namespace urma {

namespace {
const char *FlowControlModeToStr(FlowControlMode mode)
{
    switch (mode) {
        case FlowControlMode::RX_FC:
            return "rx_fc";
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
#define ENV_URMA_EPOLL_HANDLE_MODE "UBS_EPOLL_MODE"
#define ENV_URMA_BUF_DIRECT_INIT_SIZE_MB "UBS_BUF_DIRECT_INIT_SIZE_MB"
#define ENV_URMA_BUF_INIT_SIZE_MB "UBS_BUF_INIT_SIZE_MB"
#define ENV_UBS_BUF_BLOCK_SIZE_MB "UBS_BUF_BLOCK_SIZE_MB"
#define ENV_UBS_BUF_BATCH_SIZE "UBS_BUF_BATCH_SIZE"
#define ENV_UBS_BUF_SHRINK_ENABLE "UBS_BUF_SHRINK_ENABLE"
#define ENV_UBS_BUF_SHRINK_FREE_RATIO "UBS_BUF_SHRINK_FREE_RATIO"
#define ENV_UBS_BUF_SHRINK_MIN_FREE_BLOCKS "UBS_BUF_SHRINK_MIN_FREE_BLOCKS"
#define ENV_UBS_BUF_SHRINK_MIN_RESIDENT_MINI_BLOCKS "UBS_BUF_SHRINK_MIN_RESIDENT_MINI_BLOCKS"
#define ENV_UBS_BUF_SHRINK_MIN_RESIDENT_DIRECT_BLOCKS "UBS_BUF_SHRINK_MIN_RESIDENT_DIRECT_BLOCKS"
#define ENV_UBS_BUF_SHRINK_DECAY_MS "UBS_BUF_SHRINK_DECAY_MS"
#define ENV_UBS_BUF_SHRINK_TICK_MS "UBS_BUF_SHRINK_TICK_MS"
#define ENV_UBS_BUF_SHRINK_COOLDOWN_MS "UBS_BUF_SHRINK_COOLDOWN_MS"
#define ENV_URMA_POLLER_COUNT "UBS_POLLER_COUNT"
#define ENV_URMA_POLLER_CQ_DEPTH "UBS_POLLER_CQ_DEPTH"
#define ENV_URMA_BUF_PAGE_TYPE "UBS_BUF_PAGE_TYPE"
#define ENV_URMA_CONNECTS_BUF_DEFAULT_KB "UBS_CONNECTS_BUF_DEFAULT_KB"
#define ENV_URMA_LINK_PRIORITY "UBS_LINK_PRIORITY"
#define ENV_UBS_INLINE_DATA_THRESHOLD "UBS_INLINE_DATA_THRESHOLD"
#define ENV_URMA_WRITE_LARGE_THRESHOLD "UBS_WRITE_LARGE_THRESHOLD"
#define ENV_URMA_WRITE_SMALL_THRESHOLD "UBS_WRITE_SMALL_THRESHOLD"
#define ENV_UBS_COMPOSE_SEND_BUF_UNITS "UBS_COMPOSE_MAX_SEND_BUF_UNITS"
#define ENV_UBS_COMPOSE_LARGE_64K_UNITS "UBS_COMPOSE_MAX_LARGE_64K_UNITS"
#define ENV_UBS_TX_PLAN_MODE "UBS_TX_PLAN_MODE"
#define ENV_UBS_TX_MERGE_MAX_IOVCNT "UBS_TX_MERGE_MAX_IOVCNT"
#define ENV_URMA_RX_MAX_IN_FLIGHT "UBS_RX_MAX_IN_FLIGHT"
#define ENV_URMA_JETTY_POOL_MODE "UBS_JETTY_POOL_MODE"
#define ENV_URMA_JETTY_POOL_SHARED_TX_COUNT "UBS_JETTY_POOL_SHARED_TX_COUNT"
#define ENV_URMA_JETTY_POOL_SHARED_RX_COUNT "UBS_JETTY_POOL_SHARED_RX_COUNT"
#define ENV_UBS_FLOW_CONTROL "UBS_FLOW_CONTROL"
#define ENV_UBS_RX_CREDIT_READ_WRS "UBS_RX_CREDIT_READ_WRS"
#define ENV_URMA_CTRL_CHANNEL_MODE "UBS_CTRL_CHANNEL_MODE"
#define ENV_UBS_RX_CREDIT_BYTES "UBS_RX_CREDIT_BYTES"

std::string UrmaSetting::UBS_DEV_NAME = "";
std::string UrmaSetting::UBS_DEV_EID;
uint32_t UrmaSetting::UBS_DEV_EID_INDEX = 0;

/* C++11: out-of-line definition of the constexpr member (required when ODR-used) */
constexpr uint32_t UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
constexpr int UrmaSetting::MAX_TX_IOV_CNT;
constexpr uint32_t UrmaSetting::URMA_MEDIUM_IO_MAX_SIZE;

ub_trans_mode UrmaSetting::UBS_TRANS_MODE = ub_trans_mode::RM_CTP;
int8_t UrmaSetting::UBS_LINK_PRIORITY = UBSOCKET_LINK_PRIORITY_NOT_SET;

uint16_t UrmaSetting::UBS_POLLER_COUNT = 2;
uint32_t UrmaSetting::UBS_POLLER_CQ_DEPTH = 16384;
bool UrmaSetting::UBS_POLLER_BUSY_POLLING = false;

uint32_t UrmaSetting::UBS_BUF_POOL_SPACE_SIZE = 32;
uint16_t UrmaSetting::UBS_BUF_BLOCK_SIZE_MB = 4;
uint16_t UrmaSetting::UBS_BUF_INIT_SIZE_MB = 256;
uint32_t UrmaSetting::UBS_BUF_DIRECT_INIT_SIZE_MB = 64;
std::string UrmaSetting::UBS_BUF_PAGE_TYPE =
    "large"; /* page type: "large"(64K) | "tiny"(4K, pure CTP), unified with legacy umq block_type */
uint16_t UrmaSetting::UBS_BUF_BATCH_SIZE = 8;
uint64_t UrmaSetting::UBS_BAD_UBPORT_TTL = 300;
uint32_t UrmaSetting::UBS_KEEPALIVE_TIME = 0;
uint32_t UrmaSetting::UBS_KEEPALIVE_INTVL = 0;
uint32_t UrmaSetting::UBS_KEEPALIVE_PROBES = 1;

bool UrmaSetting::UBS_BUF_ASYNC_EXPAND = true;
bool UrmaSetting::UBS_BUF_SHRINK_ENABLE = false;
uint32_t UrmaSetting::UBS_BUF_SHRINK_FREE_RATIO = 80;
uint32_t UrmaSetting::UBS_BUF_SHRINK_MIN_FREE_BLOCKS = 0;
uint32_t UrmaSetting::UBS_BUF_SHRINK_MIN_RESIDENT_MINI_BLOCKS = 0;
uint32_t UrmaSetting::UBS_BUF_SHRINK_MIN_RESIDENT_DIRECT_BLOCKS = 0;
uint32_t UrmaSetting::UBS_BUF_SHRINK_DECAY_MS = 60000;
uint32_t UrmaSetting::UBS_BUF_SHRINK_TICK_MS = 1000;
uint32_t UrmaSetting::UBS_BUF_SHRINK_COOLDOWN_MS = 200;
uint32_t UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB = 128;
uint32_t UrmaSetting::UBS_INLINE_DATA_THRESHOLD =
    2048; /* inline budget in bytes (incl. header); effective dispatch threshold = value - URMA_INLINE_MESSAGE_CTRL_COST (default 2048-48=2000, the historical behavior) */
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
    256; /* rx reorder window bound; must exceed max ctrl msgs per send_buf (cap/alloc_unit) or the overflow path drops events */
/* Flow control defaults to rx_fc (all connections' in-flight READ WRs share one credit pool);
 * opt out with UBS_FLOW_CONTROL=none. Auto-disabled with a warning under busy_poll, where the
 * poller never blocks and therefore cannot be woken. */
FlowControlMode UrmaSetting::UBS_FLOW_CONTROL = FlowControlMode::RX_FC;
/* WR side of the same credit pool: bounds outstanding READ WRs, which the byte window cannot
 * express for small packets (8MiB/128B would admit ~64K WRs). 2048 WRs leaves the process-level
 * batch floor at limit/16 = 128 WRs while staying inside the per-connection JFS depth (8K);
 * <8KB packets bind on this dimension first. */
uint32_t UrmaSetting::UBS_RX_CREDIT_READ_WRS = 2048;
/* In-flight READ byte window (memory-side bound of the same credit pool). 8MiB keeps the
 * receive-side block working set bounded regardless of message size; the WR limit above
 * remains the SQ-occupancy safety net. */
uint64_t UrmaSetting::UBS_RX_CREDIT_BYTES = 8ULL * 1024 * 1024;
EpollHandleMode UrmaSetting::UBS_EPOLL_MODE = POLLER;
UrmaJettyType UrmaSetting::UBS_JETTY_POOL_MODE = JETTY_TYPE_SHARED; /* env "dedicated" | "shared", RC forces dedicated */
uint32_t UrmaSetting::UBS_JETTY_POOL_SHARED_TX_COUNT = 128;      /* shared pool send pJetty count */
uint32_t UrmaSetting::UBS_JETTY_POOL_SHARED_RX_COUNT = 4;             /* total shared jfr count, split across pool ctxs */
CtrlChannelMode UrmaSetting::UBS_CTRL_CHANNEL_MODE = CtrlChannelMode::ISOLATED; /* env "isolated" | "shared"(default) */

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
        {"UBS_OPT_LINK_HANDSHAKE_ENABLE",
         GlobalSetting::UBS_HAND_SHAKE_MODE == UBHandshakeMode::UB_SOCK_OPT ? "true" : "false"},
        {"UBS_LINK_PRIORITY", std::to_string(UBS_LINK_PRIORITY)},
        {"UBS_DEV_NAME", UBS_DEV_NAME},
        {"UBS_DEV_EID_INDEX", std::to_string(UBS_DEV_EID_INDEX)},
        {"UBS_EPOLL_MODE", UBS_EPOLL_MODE == POLLER ? "poller" : "epoll"},
        {"UBS_POLLER_COUNT", std::to_string(UBS_POLLER_COUNT)},
        {"UBS_POLLER_CQ_DEPTH", std::to_string(UBS_POLLER_CQ_DEPTH)},
        {"UBS_BUF_PAGE_TYPE", UBS_BUF_PAGE_TYPE},
        {"UBS_CONNECTS_BUF_DEFAULT_KB", std::to_string(UBS_CONNECTS_BUF_DEFAULT_KB)},
        {"UBS_INLINE_DATA_THRESHOLD", std::to_string(UBS_INLINE_DATA_THRESHOLD)},
        {"UBS_DIRECT_IO_ENABLE", GlobalSetting::UBS_DIRECT_IO_ENABLE ? "true" : "false"},
        {"UBS_WRITE_LARGE_THRESHOLD", std::to_string(UBS_WRITE_LARGE_THRESHOLD)},
        {"UBS_RX_MAX_IN_FLIGHT", std::to_string(UBS_RX_MAX_IN_FLIGHT)},
        {"UBS_JETTY_POOL_MODE", UBS_JETTY_POOL_MODE == JETTY_TYPE_DEDICATED ? "dedicated" : "shared"},
        {"UBS_JETTY_POOL_SHARED_TX_COUNT", std::to_string(UBS_JETTY_POOL_SHARED_TX_COUNT)},
        {"UBS_JETTY_POOL_SHARED_RX_COUNT", std::to_string(UBS_JETTY_POOL_SHARED_RX_COUNT)},
        {"UBS_CTRL_CHANNEL_MODE", UBS_CTRL_CHANNEL_MODE == CtrlChannelMode::ISOLATED ? "isolated" : "shared"},
        {"UBS_FLOW_CONTROL", FlowControlModeToStr(UBS_FLOW_CONTROL)},
        {"UBS_RX_CREDIT_READ_WRS", std::to_string(UBS_RX_CREDIT_READ_WRS)},
        {"UBS_RX_CREDIT_BYTES", std::to_string(UBS_RX_CREDIT_BYTES)},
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
     * PAGE_TYPE levels "large"(64K) / "tiny"(4K, pure CTP) must divide the 16MB block (FixedAllocator init),
     * CONNECTS_BUF <=256 KB (per-connection send/recv ring upper bound: 256KB/128B = 2048 slots,
     * x2.2 = 4506 JFS/JFR depth, staying below the 8K/32K hardware depth caps; the wire
     * buffer_offset itself allows 16bit x 128B = 8MB), and it must be a power of two:
     * non-power-of-two values are rounded down in LoadEnv instead of being rejected,
     * JFS/JFR_DEPTH upper bound is device max_xxx_depth (checked at create time). */
    Int64Rule rules_int64[] = {{ENV_URMA_EID_IDX, false, 0, 256},
                               {ENV_URMA_BUF_DIRECT_INIT_SIZE_MB, false, 1, UINT16_MAX},
                               {"UBS_BUF_DIRECT_INIT_BLOCK_COUNT", false, 1, 2048},
                               {"UBS_BUF_EXPAND_SIZE_MB", false, 2, 128},
                               {ENV_URMA_BUF_INIT_SIZE_MB, false, 1, UINT16_MAX},
                               {ENV_UBS_BUF_BLOCK_SIZE_MB, false, 2, 128},
                               {ENV_UBS_BUF_BATCH_SIZE, false, 2, 256},
                               {ENV_UBS_BUF_SHRINK_ENABLE, false, 0, 1},
                               {ENV_UBS_BUF_SHRINK_FREE_RATIO, false, 0, 100},
                               {ENV_UBS_BUF_SHRINK_MIN_FREE_BLOCKS, false, 0, 65536},
                               {ENV_UBS_BUF_SHRINK_MIN_RESIDENT_MINI_BLOCKS, false, 0, 65536},
                               {ENV_UBS_BUF_SHRINK_MIN_RESIDENT_DIRECT_BLOCKS, false, 0, 65536},
                               {ENV_UBS_BUF_SHRINK_DECAY_MS, false, 0, 60000},
                               {ENV_UBS_BUF_SHRINK_TICK_MS, false, 50, 60000},
                               {ENV_UBS_BUF_SHRINK_COOLDOWN_MS, false, 0, 60000},
                               {ENV_URMA_POLLER_COUNT, false, 1, 16},
                               {ENV_URMA_POLLER_CQ_DEPTH, false, 4096, UINT32_MAX},
                               {ENV_URMA_CONNECTS_BUF_DEFAULT_KB, false, 4, 256},
                               {ENV_URMA_LINK_PRIORITY, false, UBSOCKET_LINK_PRIORITY_NOT_SET, URMA_MAX_PRIORITY},
                               {ENV_UBS_INLINE_DATA_THRESHOLD, false, 256, 4096},
                               {ENV_URMA_WRITE_LARGE_THRESHOLD, false, 0, 1024},
                               {ENV_URMA_WRITE_SMALL_THRESHOLD, false, 1, 32},
                               {ENV_UBS_COMPOSE_SEND_BUF_UNITS, false, 1, 511},
                               {ENV_UBS_COMPOSE_LARGE_64K_UNITS, false, 4, 64},
                               {ENV_URMA_RX_MAX_IN_FLIGHT, false, 1, 65536},
                               {ENV_UBS_RX_CREDIT_READ_WRS, false, 64, 8 * 1024},
                               {ENV_UBS_RX_CREDIT_BYTES, false, 1024 * 1024, 1024L * 1024 * 1024},
                               {ENV_UBS_TX_MERGE_MAX_IOVCNT, false, 1, 65536},
                               {ENV_URMA_JETTY_POOL_SHARED_TX_COUNT, false, 1, SHARED_TX_COUNT_MAX},
                               {ENV_URMA_JETTY_POOL_SHARED_RX_COUNT, false, 4, SHARED_RX_COUNT_MAX}};

    /* str enum rules: name, required, enum */
    StrEnumRule rules_str_enum[] = {{ENV_URMA_BUF_PAGE_TYPE, false, "large|tiny"},
                                    {ENV_URMA_EPOLL_HANDLE_MODE, false, "poller|epoll"},
                                    {ENV_UBS_TX_PLAN_MODE, false, "threshold|merge|compose|auto"},
                                    {ENV_URMA_JETTY_POOL_MODE, false, "dedicated|shared"},
                                    {ENV_URMA_CTRL_CHANNEL_MODE, false, "isolated|shared"},
                                    {ENV_UBS_FLOW_CONTROL, false, "none|rx_fc|tx_rx_fc"}};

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

    if (GS::GetEnvAndValidateNotEmpty(ENV_URMA_DEV_NAME, str_env_value)) {
        UBS_DEV_NAME = str_env_value;
    }

    if (GS::GetEnvAndValidate(ENV_URMA_EID_IDX, int64_env_value)) {
        UBS_DEV_EID_INDEX = static_cast<uint32_t>(int64_env_value);
    }

    if (GS::GetEnvAndValidate(ENV_URMA_EPOLL_HANDLE_MODE, str_env_value)) {
        UBS_EPOLL_MODE = (str_env_value == "epoll") ? EPOLL : POLLER;
    }
    if (GS::GetEnvAndValidate(ENV_URMA_POLLER_COUNT, int64_env_value)) {
        UBS_POLLER_COUNT = static_cast<uint16_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_POLLER_CQ_DEPTH, int64_env_value)) {
        UBS_POLLER_CQ_DEPTH = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_BUF_PAGE_TYPE, str_env_value)) {
        UBS_BUF_PAGE_TYPE = str_env_value;
    }
    if (GS::GetEnvAndValidate(ENV_URMA_CONNECTS_BUF_DEFAULT_KB, int64_env_value)) {
        const uint32_t raw_kb = static_cast<uint32_t>(int64_env_value);
        const uint32_t pow2_kb = Func::FloorPow2(raw_kb);
        if (pow2_kb != raw_kb) {
            UBS_VLOG_WARN("UBS_CONNECTS_BUF_DEFAULT_KB=%u is not a power of two, rounded down to %u", raw_kb, pow2_kb);
        }
        UBS_CONNECTS_BUF_DEFAULT_KB = pow2_kb;
    }
    if (GS::GetEnvAndValidate(ENV_URMA_LINK_PRIORITY, int64_env_value)) {
        UBS_LINK_PRIORITY = static_cast<int8_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_INLINE_DATA_THRESHOLD, int64_env_value)) {
        UBS_INLINE_DATA_THRESHOLD = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_TX_PLAN_MODE, str_env_value)) {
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
    if (GS::GetEnvAndValidate(ENV_URMA_WRITE_LARGE_THRESHOLD, int64_env_value)) {
        UBS_WRITE_LARGE_THRESHOLD = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_WRITE_SMALL_THRESHOLD, int64_env_value)) {
        UBS_WRITE_SMALL_THRESHOLD = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_COMPOSE_SEND_BUF_UNITS, int64_env_value)) {
        UBS_COMPOSE_MAX_SEND_BUF_UNITS = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_COMPOSE_LARGE_64K_UNITS, int64_env_value)) {
        UBS_COMPOSE_MAX_LARGE_64K_UNITS = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_TX_MERGE_MAX_IOVCNT, int64_env_value)) {
        UBS_TX_MERGE_MAX_IOVCNT = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_RX_MAX_IN_FLIGHT, int64_env_value)) {
        UBS_RX_MAX_IN_FLIGHT = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_FLOW_CONTROL, str_env_value)) {
        /* StrEnumRule has validated the value is "none" | "rx_fc" | "tx_rx_fc" */
        UBS_FLOW_CONTROL = (str_env_value == "rx_fc")   ? FlowControlMode::RX_FC
                           : (str_env_value == "tx_rx_fc") ? FlowControlMode::TX_RX_FC
                                                           : FlowControlMode::NONE;
    }
    if (GS::GetEnvAndValidate(ENV_UBS_RX_CREDIT_READ_WRS, int64_env_value)) {
        UBS_RX_CREDIT_READ_WRS = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_RX_CREDIT_BYTES, int64_env_value)) {
        UBS_RX_CREDIT_BYTES = static_cast<uint64_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate("UBS_BUF_EXPAND_SIZE_MB", int64_env_value)) {
        UBS_BUF_BLOCK_SIZE_MB = static_cast<uint16_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_BUF_BLOCK_SIZE_MB, int64_env_value)) {
        UBS_BUF_BLOCK_SIZE_MB = static_cast<uint16_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_BUF_INIT_SIZE_MB, int64_env_value)) {
        UBS_BUF_INIT_SIZE_MB = static_cast<uint16_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_BUF_BATCH_SIZE, int64_env_value)) {
        UBS_BUF_BATCH_SIZE = static_cast<uint16_t>(int64_env_value);
    }
    UBS_BUF_SHRINK_ENABLE = GS::GetEnvAndValidate(ENV_UBS_BUF_SHRINK_ENABLE, int64_env_value) && int64_env_value == 1;
    if (GS::GetEnvAndValidate("UBS_BUF_DIRECT_INIT_BLOCK_COUNT", int64_env_value)) {
        const uint32_t blockMb = UBS_BUF_SHRINK_ENABLE ? UBS_BUF_BLOCK_SIZE_MB : 16;
        UBS_BUF_DIRECT_INIT_SIZE_MB = static_cast<uint32_t>(int64_env_value) * blockMb;
    }
    if (GS::GetEnvAndValidate(ENV_URMA_BUF_DIRECT_INIT_SIZE_MB, int64_env_value)) {
        UBS_BUF_DIRECT_INIT_SIZE_MB = static_cast<uint16_t>(int64_env_value);
    }
    if (UBS_BUF_SHRINK_ENABLE) {
        UBS_BUF_SHRINK_FREE_RATIO = 80;
        UBS_BUF_SHRINK_MIN_FREE_BLOCKS = 0;
        UBS_BUF_SHRINK_MIN_RESIDENT_MINI_BLOCKS = 0;
        UBS_BUF_SHRINK_MIN_RESIDENT_DIRECT_BLOCKS = 0;
        UBS_BUF_SHRINK_DECAY_MS = 60000;
        UBS_BUF_SHRINK_TICK_MS = 1000;
        UBS_BUF_SHRINK_COOLDOWN_MS = 200;
        if (GS::GetEnvAndValidate(ENV_UBS_BUF_SHRINK_FREE_RATIO, int64_env_value)) {
            UBS_BUF_SHRINK_FREE_RATIO = static_cast<uint32_t>(int64_env_value);
        }
        if (GS::GetEnvAndValidate(ENV_UBS_BUF_SHRINK_MIN_FREE_BLOCKS, int64_env_value)) {
            UBS_BUF_SHRINK_MIN_FREE_BLOCKS = static_cast<uint32_t>(int64_env_value);
        }
        if (GS::GetEnvAndValidate(ENV_UBS_BUF_SHRINK_MIN_RESIDENT_MINI_BLOCKS, int64_env_value)) {
            UBS_BUF_SHRINK_MIN_RESIDENT_MINI_BLOCKS = static_cast<uint32_t>(int64_env_value);
        }
        if (GS::GetEnvAndValidate(ENV_UBS_BUF_SHRINK_MIN_RESIDENT_DIRECT_BLOCKS, int64_env_value)) {
            UBS_BUF_SHRINK_MIN_RESIDENT_DIRECT_BLOCKS = static_cast<uint32_t>(int64_env_value);
        }
        if (GS::GetEnvAndValidate(ENV_UBS_BUF_SHRINK_DECAY_MS, int64_env_value)) {
            UBS_BUF_SHRINK_DECAY_MS = static_cast<uint32_t>(int64_env_value);
        }
        if (GS::GetEnvAndValidate(ENV_UBS_BUF_SHRINK_TICK_MS, int64_env_value)) {
            UBS_BUF_SHRINK_TICK_MS = static_cast<uint32_t>(int64_env_value);
        }
        if (GS::GetEnvAndValidate(ENV_UBS_BUF_SHRINK_COOLDOWN_MS, int64_env_value)) {
            UBS_BUF_SHRINK_COOLDOWN_MS = static_cast<uint32_t>(int64_env_value);
        }
    }
    if (UBS_TX_PLAN_MODE == TxPlanMode::COMPOSE || UBS_TX_PLAN_MODE == TxPlanMode::AUTO) {
        UBS_VLOG_INFO("UBS_COMPOSE_MAX_SEND_BUF_UNITS=%u, UBS_COMPOSE_MAX_LARGE_64K_UNITS=%u",
                      UBS_COMPOSE_MAX_SEND_BUF_UNITS, UBS_COMPOSE_MAX_LARGE_64K_UNITS);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_JETTY_POOL_SHARED_TX_COUNT, int64_env_value)) {
        UBS_JETTY_POOL_SHARED_TX_COUNT = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_JETTY_POOL_MODE, str_env_value)) {
        /* StrEnumRule has validated the value is "dedicated" or "shared" */
        UBS_JETTY_POOL_MODE = (str_env_value == "shared") ? JETTY_TYPE_SHARED : JETTY_TYPE_DEDICATED;
    }
    if (GS::GetEnvAndValidate(ENV_URMA_JETTY_POOL_SHARED_RX_COUNT, int64_env_value)) {
        UBS_JETTY_POOL_SHARED_RX_COUNT = static_cast<uint32_t>(int64_env_value);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_CTRL_CHANNEL_MODE, str_env_value)) {
        /* StrEnumRule has validated the value is "isolated" or "shared" */
        UBS_CTRL_CHANNEL_MODE = (str_env_value == "isolated") ? CtrlChannelMode::ISOLATED : CtrlChannelMode::SHARED;
    }
    return UBS_OK;
}
} // namespace urma
} // namespace ubs
} // namespace ock