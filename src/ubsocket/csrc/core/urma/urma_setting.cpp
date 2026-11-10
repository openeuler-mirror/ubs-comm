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

namespace ock {
namespace ubs {
namespace urma {
#define ENV_URMA_DEV_NAME "UBS_DEV_NAME"
#define ENV_URMA_EID_IDX "UBS_DEV_EID_INDEX"
#define ENV_URMA_EPOLL_HANDLE_MODE "UBS_EPOLL_MODE"
#define ENV_URMA_BUF_DIRECT_INIT_COUNT "UBS_BUF_DIRECT_INIT_BLOCK_COUNT"
#define ENV_URMA_POLLER_COUNT "UBS_POLLER_COUNT"
#define ENV_URMA_POLLER_CQ_DEPTH "UBS_POLLER_CQ_DEPTH"
#define ENV_URMA_BUF_PAGE_TYPE "UBS_BUF_PAGE_TYPE"
#define ENV_URMA_CONNECTS_BUF_DEFAULT_KB "UBS_CONNECTS_BUF_DEFAULT_KB"
#define ENV_URMA_LINK_PRIORITY "UBS_LINK_PRIORITY"
#define ENV_UBS_INLINE_DATA_THRESHOLD "UBS_INLINE_DATA_THRESHOLD"
#define ENV_URMA_WRITE_LARGE_THRESHOLD "UBS_WRITE_LARGE_THRESHOLD"
#define ENV_URMA_WRITE_SMALL_THRESHOLD "UBS_WRITE_SMALL_THRESHOLD"
#define ENV_URMA_WRITE_SMALL_IO_MIN_SIZE "UBS_WRITE_SMALL_IO_MIN_SIZE"
#define ENV_URMA_WRITE_SMALL_IO_MAX_SIZE "UBS_WRITE_SMALL_IO_MAX_SIZE"
#define ENV_UBS_COMPOSE_SEND_BUF_UNITS "UBS_COMPOSE_MAX_SEND_BUF_UNITS"
#define ENV_UBS_COMPOSE_LARGE_64K_UNITS "UBS_COMPOSE_MAX_LARGE_64K_UNITS"
#define ENV_UBS_TX_PLAN_MODE "UBS_TX_PLAN_MODE"
#define ENV_UBS_TX_MERGE_MAX_IOVCNT "UBS_TX_MERGE_MAX_IOVCNT"
#define ENV_UBS_TX_COMPOSE_MAX_IOVCNT "UBS_TX_COMPOSE_MAX_IOVCNT"
#define ENV_URMA_RX_MAX_IN_FLIGHT "UBS_RX_MAX_IN_FLIGHT"

std::string UrmaSetting::UBS_DEV_NAME = "";
std::string UrmaSetting::UBS_DEV_EID;
uint32_t UrmaSetting::UBS_DEV_EID_INDEX = 0;

/* C++11: out-of-line definition of the constexpr member (required when ODR-used) */
constexpr uint32_t UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;

ub_trans_mode UrmaSetting::UBS_TRANS_MODE = ub_trans_mode::RM_CTP;
int8_t UrmaSetting::UBS_LINK_PRIORITY = UBSOCKET_LINK_PRIORITY_NOT_SET;

uint16_t UrmaSetting::UBS_POLLER_COUNT = 2;
uint32_t UrmaSetting::UBS_POLLER_CQ_DEPTH = 16384;
bool UrmaSetting::UBS_POLLER_BUSY_POLLING = false;

uint32_t UrmaSetting::UBS_BUF_POOL_SPACE_SIZE = 32;
uint16_t UrmaSetting::UBS_BUF_EXPAND_SIZE_MB = 16;
uint16_t UrmaSetting::UBS_BUF_INIT_SIZE_MB = 256;
uint16_t UrmaSetting::UBS_BUF_DIRECT_INIT_BLOCK_COUNT = 4;
std::string UrmaSetting::UBS_BUF_PAGE_TYPE = "large"; /* page type: "large"(64K) | "tiny"(4K, pure CTP), unified with legacy umq block_type */
uint64_t UrmaSetting::UBS_BAD_UBPORT_TTL = 300;
uint32_t UrmaSetting::UBS_KEEPALIVE_TIME = 180;
uint32_t UrmaSetting::UBS_KEEPALIVE_INTVL = 0;
uint32_t UrmaSetting::UBS_KEEPALIVE_PROBES = 1;

bool UrmaSetting::UBS_BUF_ASYNC_EXPAND = true;
uint32_t UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB = 128;
uint32_t UrmaSetting::UBS_INLINE_DATA_THRESHOLD = 2048; /* inline budget in bytes (incl. header); effective dispatch threshold = value - URMA_INLINE_MESSAGE_CTRL_COST (default 2048-48=2000, the historical behavior) */
uint32_t UrmaSetting::UBS_WRITE_LARGE_THRESHOLD = 64; /* large-iov batching threshold in ThresholdTxPlanBuilder; 0 = flush each large iov individually */
uint32_t UrmaSetting::UBS_WRITE_SMALL_THRESHOLD = 16; /* small-iov merge cap in ThresholdTxPlanBuilder: an INLINE batch holds at most this many iovs */
uint32_t UrmaSetting::UBS_WRITE_SMALL_IO_MIN_SIZE = 4096; /* union mode: iovs smaller than this (bytes) are not aggregated */
uint32_t UrmaSetting::UBS_WRITE_SMALL_IO_MAX_SIZE = 16384; /* union mode: iovs larger than this (bytes) are not aggregated; capped by one mini block payload */
/* compose: send_buf units (128B each) per message, 16 -> 2KB */
uint32_t UrmaSetting::UBS_COMPOSE_MAX_SEND_BUF_UNITS = 16;
/* compose: large-IO payload cap per message in 64KB units, 64 -> 4MB */
uint32_t UrmaSetting::UBS_COMPOSE_MAX_LARGE_64K_UNITS = 64;
/* send plan builder selection from UBS_TX_PLAN_MODE: threshold | merge | union | compose */
TxPlanMode UrmaSetting::UBS_TX_PLAN_MODE = TxPlanMode::THRESHOLD;
uint32_t UrmaSetting::UBS_TX_MERGE_MAX_IOVCNT = 8; /* merge 模式: writev iov 个数下限, 小于则跳过 merge 回退 threshold 原始流程 */
/* compose 模式: writev iov 个数下限, 小于则跳过 compose 回退 threshold 原始流程 */
uint32_t UrmaSetting::UBS_TX_COMPOSE_MAX_IOVCNT = 100;
uint32_t UrmaSetting::UBS_RX_MAX_IN_FLIGHT = 256;     /* rx reorder window bound; must exceed max ctrl msgs per send_buf (cap/alloc_unit) or the overflow path drops events */
EpollHandleMode UrmaSetting::UBS_EPOLL_MODE = POLLER;

void UrmaSetting::Init() noexcept
{
    AddRules();
    auto result = LoadEnv();
    if (result != UBS_OK) {
        UBS_VLOG_ERR("initialize failed as options are invalid");
        return;
    }
}

void UrmaSetting::AddRules()
{
    /* int64 rule: name, required, min, max
     * ranges below MUST stay aligned with consumer-layer hard constraints:
     * POLLER_COUNT <=16 (UrmaAggPollerSet::VerifyOptions), CQ_DEPTH >=4096 (UrmaPoller silent
     * PAGE_TYPE levels "large"(64K) / "tiny"(4K, pure CTP) must divide the 16MB block (FixedAllocator init),
     * CONNECTS_BUF <=65536 KB (wire buffer_offset: 16bit x 1KB = 64MB addressing limit),
     * JFS/JFR_DEPTH upper bound is device max_xxx_depth (checked at create time). */
    Int64Rule rules_int64[] = {{ENV_URMA_EID_IDX, false, 0, 256},
                               {ENV_URMA_BUF_DIRECT_INIT_COUNT, false, 1, 2048},
                               {ENV_URMA_POLLER_COUNT, false, 1, 16},
                               {ENV_URMA_POLLER_CQ_DEPTH, false, 4096, UINT32_MAX},
                               {ENV_URMA_CONNECTS_BUF_DEFAULT_KB, false, 4, 65536},
                               {ENV_URMA_LINK_PRIORITY, false, UBSOCKET_LINK_PRIORITY_NOT_SET, URMA_MAX_PRIORITY},
                               {ENV_UBS_INLINE_DATA_THRESHOLD, false, 256, 4096},
                               {ENV_URMA_WRITE_LARGE_THRESHOLD, false, 0, 1024},
                               {ENV_URMA_WRITE_SMALL_THRESHOLD, false, 1, 32},
                               {ENV_URMA_WRITE_SMALL_IO_MIN_SIZE, false, 0, 16384},
                               {ENV_URMA_WRITE_SMALL_IO_MAX_SIZE, false, 0, 65536},
                               {ENV_UBS_COMPOSE_SEND_BUF_UNITS, false, 1, 511},
                               {ENV_UBS_COMPOSE_LARGE_64K_UNITS, false, 4, 64},
                               {ENV_URMA_RX_MAX_IN_FLIGHT, false, 1, 65536},
                               {ENV_UBS_TX_MERGE_MAX_IOVCNT, false, 1, 65536},
                               {ENV_UBS_TX_COMPOSE_MAX_IOVCNT, false, 1, 65536}};

    /* str enum rules: name, required, enum */
    StrEnumRule rules_str_enum[] = {{ENV_URMA_BUF_PAGE_TYPE, false, "large|tiny"},
                                    {ENV_URMA_EPOLL_HANDLE_MODE, false, "poller|epoll"},
                                    {ENV_UBS_TX_PLAN_MODE, false, "threshold|merge|union|compose"}};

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
    int64_t int64EnvValue = 0;
    std::string strEnvValue;
    using GS = GlobalSetting;

    if (GS::GetEnvAndValidateNotEmpty(ENV_URMA_DEV_NAME, strEnvValue)) {
        UBS_DEV_NAME = strEnvValue;
    }

    if (GS::GetEnvAndValidate(ENV_URMA_EID_IDX, int64EnvValue)) {
        UBS_DEV_EID_INDEX = static_cast<uint32_t>(int64EnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_URMA_EPOLL_HANDLE_MODE, strEnvValue)) {
        UBS_EPOLL_MODE = (strEnvValue == "epoll") ? EPOLL : POLLER;
    }
    if (GS::GetEnvAndValidate(ENV_URMA_POLLER_COUNT, int64EnvValue)) {
        UBS_POLLER_COUNT = static_cast<uint16_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_POLLER_CQ_DEPTH, int64EnvValue)) {
        UBS_POLLER_CQ_DEPTH = static_cast<uint32_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_BUF_PAGE_TYPE, strEnvValue)) {
        UBS_BUF_PAGE_TYPE = strEnvValue;
    }
    if (GS::GetEnvAndValidate(ENV_URMA_CONNECTS_BUF_DEFAULT_KB, int64EnvValue)) {
        UBS_CONNECTS_BUF_DEFAULT_KB = static_cast<uint32_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_LINK_PRIORITY, int64EnvValue)) {
        UBS_LINK_PRIORITY = static_cast<int8_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_INLINE_DATA_THRESHOLD, int64EnvValue)) {
        UBS_INLINE_DATA_THRESHOLD = static_cast<uint32_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_TX_PLAN_MODE, strEnvValue)) {
        /* StrEnumRule already restricts values to "threshold|merge|union|compose"; the else branch is defensive */
        if (strEnvValue == "merge") {
            UBS_TX_PLAN_MODE = TxPlanMode::MERGE;
        } else if (strEnvValue == "union") {
            UBS_TX_PLAN_MODE = TxPlanMode::UNION;
        } else if (strEnvValue == "compose") {
            UBS_TX_PLAN_MODE = TxPlanMode::COMPOSE;
        } else {
            UBS_TX_PLAN_MODE = TxPlanMode::THRESHOLD;
        }
        UBS_VLOG_INFO("UBS_TX_PLAN_MODE=%s(%d)", strEnvValue.c_str(), static_cast<int>(UBS_TX_PLAN_MODE));
    }
    if (GS::GetEnvAndValidate(ENV_URMA_WRITE_LARGE_THRESHOLD, int64EnvValue)) {
        UBS_WRITE_LARGE_THRESHOLD = static_cast<uint32_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_WRITE_SMALL_THRESHOLD, int64EnvValue)) {
        UBS_WRITE_SMALL_THRESHOLD = static_cast<uint32_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_WRITE_SMALL_IO_MIN_SIZE, int64EnvValue)) {
        UBS_WRITE_SMALL_IO_MIN_SIZE = static_cast<uint32_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_WRITE_SMALL_IO_MAX_SIZE, int64EnvValue)) {
        UBS_WRITE_SMALL_IO_MAX_SIZE = static_cast<uint32_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_COMPOSE_SEND_BUF_UNITS, int64EnvValue)) {
        UBS_COMPOSE_MAX_SEND_BUF_UNITS = static_cast<uint32_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_COMPOSE_LARGE_64K_UNITS, int64EnvValue)) {
        UBS_COMPOSE_MAX_LARGE_64K_UNITS = static_cast<uint32_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_TX_MERGE_MAX_IOVCNT, int64EnvValue)) {
        UBS_TX_MERGE_MAX_IOVCNT = static_cast<uint32_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_UBS_TX_COMPOSE_MAX_IOVCNT, int64EnvValue)) {
        UBS_TX_COMPOSE_MAX_IOVCNT = static_cast<uint32_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_RX_MAX_IN_FLIGHT, int64EnvValue)) {
        UBS_RX_MAX_IN_FLIGHT = static_cast<uint32_t>(int64EnvValue);
    }
    if (GS::GetEnvAndValidate(ENV_URMA_BUF_DIRECT_INIT_COUNT, int64EnvValue)) {
        UBS_BUF_DIRECT_INIT_BLOCK_COUNT = static_cast<uint16_t>(int64EnvValue);
    }
    if (UBS_TX_PLAN_MODE == TxPlanMode::COMPOSE) {
        UBS_VLOG_INFO(
            "UBS_COMPOSE_MAX_SEND_BUF_UNITS=%u, UBS_COMPOSE_MAX_LARGE_64K_UNITS=%u, UBS_TX_COMPOSE_MAX_IOVCNT=%u",
            UBS_COMPOSE_MAX_SEND_BUF_UNITS, UBS_COMPOSE_MAX_LARGE_64K_UNITS, UBS_TX_COMPOSE_MAX_IOVCNT);
    }
    return UBS_OK;
}
} // namespace urma
} // namespace ubs
} // namespace ock