/*
* Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include "umq_setting.h"
#include <arpa/inet.h>  // 包含 inet_pton、inet_ntop 函数
#include <sys/socket.h> // 包含 AF_INET、AF_INET6 等地址族常量
#include <cstdlib>
#include "core/ubsocket_socket_helper.h"
#include "umq_qbuf_list.h"

namespace ock {
namespace ubs {
namespace umq {
#define ENV_UMQ_INITIAL_CREDIT "UBSOCKET_INITIAL_CREDIT"
#define ENV_UMQ_MAX_CREDIT_PER_REQUEST "UBSOCKET_MAX_CREDIT_PER_REQUEST"
#define ENV_UMQ_MIN_RESERVED_CREDIT "UBSOCKET_MIN_RESERVED_CREDIT"
#define ENV_UMQ_BLOCK_TYPE "UBSOCKET_BLOCK_TYPE"
#define ENV_UMQ_MEM_POOL_INIT_SIZE "UBSOCKET_POOL_INITIAL_SIZE"
#define ENV_UMQ_MEM_POOL_MAX_SIZE "UBSOCKET_POOL_MAX_SIZE"
#define ENV_UMQ_BUF_POOL_DEPTH "UBSOCKET_BUF_POOL_DEPTH"
#define ENV_UMQ_UBF_POOL_DEPTH "UBSOCKET_BUF_POOL_DEPTH"
#define ENV_UMQ_TINY_POOL_ENABLE "UBSOCKET_UMQ_TINY_POOL_ENABLE"
#define ENV_UMQ_TINY_POOL_BLOCK_SIZE "UBSOCKET_UMQ_TINY_POOL_BLOCK_SIZE"
#define ENV_UMQ_TINY_POOL_BLOCK_COUNT "UBSOCKET_UMQ_TINY_POOL_BLOCK_COUNT"
#define ENV_UMQ_TLS_TINY_POOL_DEPTH "UBSOCKET_UMQ_TLS_TINY_POOL_DEPTH"
#define ENV_UMQ_TLS_EXPAND_TINY_POOL_DEPTH "UBSOCKET_UMQ_TLS_EXPAND_TINY_POOL_DEPTH"
#define ENV_UMQ_SCHEDULE_POLICY "UBSOCKET_SCHEDULE_POLICY"
#define ENV_UMQ_UB_TRANS_MODE "UBSOCKET_UB_TRANS_MODE"
#define ENV_UMQ_FLOW_CONTROL_ENABLED "UBSOCKET_FLOW_CONTROL_ENABLE"
#define ENV_UMQ_RANDOM_ROUTE "UBSOCKET_RANDOM_ROUTE"
#define ENV_UMQ_LINK_PRIORITY "UBSOCKET_LINK_PRIORITY"
#define ENV_UMQ_TP_TYPE "UBSOCKET_JETTY_TYPE"
#define ENV_UMQ_TP_POOL_SIZE "UBSOCKET_JETTY_POOL_SIZE"
#define ENV_UMQ_O3_TIMEOUT_MS "UBSOCKET_O3_TIMEOUT_MS"
#define ENV_UMQ_SIZE_CLASS_COUNT "UBSOCKET_SIZE_CLASS_COUNT"
#define ENV_UMQ_SIZE_CLASS_STEP_MULTIPLIER "UBSOCKET_SIZE_CLASS_STEP_MULTIPLIER"
#define ENV_UMQ_LAZY_INIT_BLOCK_SIZE_THRESHOLD "UBSOCKET_LAZY_INIT_BLOCK_SIZE_THRESHOLD"

#define DEFAULT_DEV_SCHEDULE_POLICY "affinity_priority"
#define ROUND_ROBIN_DEV_SCHEDULE_POLICY "rr"
#define CPU_AFFINITY_DEV_SCHEDULE_POLICY "affinity"
#define CPU_AFFINITY_PRIORITY_DEV_SCHEDULE_POLICY "affinity_priority"

umq_buf_block_size_t UmqSetting::IO_BLOCK_TYPE = BLOCK_SIZE_4K;
umq_buf_block_size_t UmqSetting::UMQ_POOL_BASE_BLOCK_SIZE = BLOCK_SIZE_4K;
uint32_t UmqSetting::UMQ_SIZE_CLASS_COUNT = 3;
uint32_t UmqSetting::UMQ_SIZE_CLASS_STEP_MULTIPLIER = 16;
uint64_t UmqSetting::UMQ_LAZY_INIT_BLOCK_SIZE_THRESHOLD = 1048576;
uint16_t UmqSetting::UMQ_FC_DEFAULT_CREDIT = 16L;
uint16_t UmqSetting::UMQ_FC_MAX_CREDIT = 256L;
uint16_t UmqSetting::UMQ_FC_MIN_CREDIT = 2;
uint64_t UmqSetting::UMQ_MEM_POOL_INIT_SIZE_MB = 200;
uint64_t UmqSetting::UMQ_MEM_POOL_MAX_SIZE_MB = 2048;
uint64_t UmqSetting::UMQ_BUF_POOL_DEPTH = 1536;
bool UmqSetting::UMQ_TINY_POOL_ENABLE = true;
umq_tiny_buf_block_size_t UmqSetting::UMQ_TINY_POOL_BLOCK_SIZE = TINY_BLOCK_SIZE_1K;
uint32_t UmqSetting::UMQ_TINY_POOL_BLOCK_COUNT = 8192;
uint64_t UmqSetting::UMQ_TLS_TINY_POOL_DEPTH = 8192;
int UmqSetting::UMQ_PROCESS_SOCKET_ID = -1;
std::vector<uint32_t> UmqSetting::UMQ_ALL_SOCKET_IDS = {};
uint32_t UmqSetting::UMQ_POST_BATCH_MAX = 256UL;
uint32_t UmqSetting::UMQ_EID_INDEX = 0;
std::string UmqSetting::UMQ_DEV_NAME = "";
std::string UmqSetting::UMQ_DEV_IP = "";
std::string UmqSetting::UMQ_DEV_SRC_EID_STR = "";
umq_eid_t UmqSetting::UMQ_LOCAL_EID = {};
std::string UmqSetting::UMQ_DEV_SCHEDULE_POLICY_NAME = DEFAULT_DEV_SCHEDULE_POLICY;
dev_schedule_policy UmqSetting::UMQ_DEV_SCHEDULE_POLICY = CPU_AFFINITY_PRIORITY;
// TODO: 根据 UBS_TRANS_MODE 来设置 UMQ_TRANS_MODE, 待增加 ENV转换器
umq_trans_mode_t UmqSetting::UMQ_TRANS_MODE = UMQ_TRANS_MODE_UB;
ub_trans_mode UmqSetting::UMQ_UB_TRANS_MODE = RM_TP;
umq_tp_mode_t UmqSetting::UMQ_UB_TP_MODE = UMQ_TM_RM;
umq_tp_type_t UmqSetting::UMQ_UB_TP_TYPE = UMQ_TP_TYPE_RTP;
bool UmqSetting::UMQ_IS_BONDING = false;
bool UmqSetting::UMQ_FLOW_CONTROL_ENABLE = false;
bool UmqSetting::UMQ_RANDOM_ROUTE = false;
int8_t UmqSetting::UMQ_LINK_PRIORITY = UBSOCKET_LINK_PRIORITY_DEFAULT;
pool_type_t UmqSetting::UMQ_TP_TYPE = POOL;
uint32_t UmqSetting::UMQ_TP_POOL_SIZE = 800;
uint64_t UmqSetting::UMQ_O3_TIMEOUT_MS = 60000;

void UmqSetting::AddRules() noexcept
{
    /* int64 rule: name, required, min, max */
    Int64Rule rules_int64[] = {{ENV_UMQ_INITIAL_CREDIT, false, 1, 1024}, // See UMQ_UB_FC_MAX_IMM_DATA
                               {ENV_UMQ_MAX_CREDIT_PER_REQUEST, false, 1, 1024},
                               {ENV_UMQ_MIN_RESERVED_CREDIT, false, 1, 1024},
                               {ENV_UMQ_MEM_POOL_INIT_SIZE, false, 1, 6144},
                               {ENV_UMQ_MEM_POOL_MAX_SIZE, false, 1, 6144},
                               {ENV_UMQ_LINK_PRIORITY, false, -1, 15},
                               {ENV_UMQ_TP_POOL_SIZE, false, 1, 1000},
                                {ENV_UMQ_TINY_POOL_BLOCK_COUNT, false, 1, std::numeric_limits<int64_t>::max()},
                                {ENV_UMQ_TLS_TINY_POOL_DEPTH, false, 0, 131072},
                                {ENV_UMQ_TLS_EXPAND_TINY_POOL_DEPTH, false, 0, std::numeric_limits<int64_t>::max()},
                                {ENV_UMQ_O3_TIMEOUT_MS, false, 2, std::numeric_limits<int64_t>::max()},
                                {ENV_UMQ_UBF_POOL_DEPTH, false, 1, std::numeric_limits<int64_t>::max()},
                                {ENV_UMQ_BUF_POOL_DEPTH, false, 1, 15360},
                                {ENV_UMQ_SIZE_CLASS_STEP_MULTIPLIER, false, 2, 1024},
                                {ENV_UMQ_SIZE_CLASS_COUNT, false, 1, UMQ_SIZE_CLASS_MAX},
                                {ENV_UMQ_LAZY_INIT_BLOCK_SIZE_THRESHOLD, false, 0, std::numeric_limits<int64_t>::max()}};

    /* str enum rules: name, required, enum */
    StrEnumRule rules_str_enum[] = {{ENV_UMQ_BLOCK_TYPE, false, "default|large"},
                                    {ENV_UMQ_TINY_POOL_ENABLE, false, "true|false"},
                                    {ENV_UMQ_TINY_POOL_BLOCK_SIZE, false, "512|1024|2048|4096|8192|1K|2K|4K|8K"},
                                    {ENV_UMQ_SCHEDULE_POLICY, false, "rr|affinity|affinity_priority"},
                                    {ENV_UMQ_UB_TRANS_MODE, false, "RC_TP|RM_TP|RM_CTP|RC_CTP"},
                                    {ENV_UMQ_FLOW_CONTROL_ENABLED, false, "true|false"},
                                    {ENV_UMQ_RANDOM_ROUTE, false, "true|false"},
                                    {ENV_UMQ_TP_TYPE, false, "single|pool"}};

    for (auto &item : rules_int64) {
        Validator::Instance().AddNumRule(item);
    }

    for (auto &item : rules_str_enum) {
        Validator::Instance().AddStrEnumRule(item);
    }

    UBS_SLOG_DEBUG(Validator::Instance().DumpString());
}

Result UmqSetting::LoadEnv() noexcept
{
    /* shared value from env */
    int64_t int64EnvValue = 0;
    std::string strEnvValue;
    using GS = GlobalSetting;

    /* load from env */

    if (GS::GetEnvAndValidate(ENV_UMQ_INITIAL_CREDIT, int64EnvValue)) {
        UMQ_FC_DEFAULT_CREDIT = static_cast<uint16_t>(int64EnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_MAX_CREDIT_PER_REQUEST, int64EnvValue)) {
        UMQ_FC_MAX_CREDIT = static_cast<uint16_t>(int64EnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_MIN_RESERVED_CREDIT, int64EnvValue)) {
        UMQ_FC_MIN_CREDIT = static_cast<uint16_t>(int64EnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_SIZE_CLASS_STEP_MULTIPLIER, int64EnvValue)) {
        uint32_t val = static_cast<uint32_t>(int64EnvValue);
        if ((val & (val - 1)) == 0 && val >= 2) {
            UMQ_SIZE_CLASS_STEP_MULTIPLIER = val;
        }
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_SIZE_CLASS_COUNT, int64EnvValue)) {
        uint32_t val = static_cast<uint32_t>(int64EnvValue);
        if (val >= 1 && val <= UMQ_SIZE_CLASS_MAX) {
            UMQ_SIZE_CLASS_COUNT = val;
        }
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_LAZY_INIT_BLOCK_SIZE_THRESHOLD, int64EnvValue)) {
        UMQ_LAZY_INIT_BLOCK_SIZE_THRESHOLD = static_cast<uint64_t>(int64EnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_MEM_POOL_INIT_SIZE, int64EnvValue)) {
        UMQ_MEM_POOL_INIT_SIZE_MB = static_cast<uint64_t>(int64EnvValue);
    }

    if (GS::GetEnv(ENV_UMQ_MEM_POOL_MAX_SIZE, int64EnvValue)) {
        UMQ_MEM_POOL_MAX_SIZE_MB = static_cast<uint64_t>(int64EnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_TINY_POOL_ENABLE, strEnvValue)) {
        UMQ_TINY_POOL_ENABLE = Func::BoolFromStr(strEnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_TINY_POOL_BLOCK_SIZE, strEnvValue)) {
        UMQ_TINY_POOL_BLOCK_SIZE = TinyBlockSizeFromStr(strEnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_TINY_POOL_BLOCK_COUNT, int64EnvValue)) {
        UMQ_TINY_POOL_BLOCK_COUNT = static_cast<uint32_t>(int64EnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_BUF_POOL_DEPTH, int64EnvValue)) {
        UMQ_BUF_POOL_DEPTH = static_cast<uint64_t>(int64EnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_TLS_TINY_POOL_DEPTH, int64EnvValue)) {
        UMQ_TLS_TINY_POOL_DEPTH = static_cast<uint64_t>(int64EnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_TP_TYPE, strEnvValue)) {
        if (strEnvValue == "pool") {
            UMQ_TP_TYPE = POOL;
        } else {
            UMQ_TP_TYPE = SINGLE;
        }
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_TP_POOL_SIZE, int64EnvValue)) {
        UMQ_TP_POOL_SIZE = static_cast<uint32_t>(int64EnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_LINK_PRIORITY, int64EnvValue)) {
        UMQ_LINK_PRIORITY = static_cast<int8_t>(int64EnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_FLOW_CONTROL_ENABLED, strEnvValue)) {
        UMQ_FLOW_CONTROL_ENABLE = Func::BoolFromStr(strEnvValue);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_RANDOM_ROUTE, strEnvValue)) {
        UMQ_RANDOM_ROUTE = Func::BoolFromStr(strEnvValue);
        UBS_VLOG_DEBUG("Current random route setting: %d\n", UMQ_RANDOM_ROUTE ? 1 : 0);
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_SCHEDULE_POLICY, strEnvValue)) {
        UMQ_DEV_SCHEDULE_POLICY_NAME = strEnvValue;
        UMQ_DEV_SCHEDULE_POLICY = SchedulePolicyFromStr(strEnvValue);
        UBS_VLOG_INFO("Current policy type: %s", UMQ_DEV_SCHEDULE_POLICY_NAME.c_str());
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_UB_TRANS_MODE, strEnvValue)) {
        std::string ub_trans_mode_str = strEnvValue;
        if (ub_trans_mode_str == "RM_TP") {
            UMQ_UB_TRANS_MODE = ub_trans_mode::RM_TP;
            UMQ_UB_TP_MODE = UMQ_TM_RM;
            UMQ_UB_TP_TYPE = UMQ_TP_TYPE_RTP;
        } else if (ub_trans_mode_str == "RM_CTP") {
            UMQ_UB_TRANS_MODE = ub_trans_mode::RM_CTP;
            UMQ_UB_TP_MODE = UMQ_TM_RM;
            UMQ_UB_TP_TYPE = UMQ_TP_TYPE_CTP;
        } else if (ub_trans_mode_str == "RC_TP") {
            UMQ_UB_TRANS_MODE = ub_trans_mode::RC_TP;
            UMQ_UB_TP_MODE = UMQ_TM_RC;
            UMQ_UB_TP_TYPE = UMQ_TP_TYPE_RTP;
        } else if (ub_trans_mode_str == "RC_CTP") {
            UMQ_UB_TRANS_MODE = ub_trans_mode::RC_CTP;
            UMQ_UB_TP_MODE = UMQ_TM_RC;
            UMQ_UB_TP_TYPE = UMQ_TP_TYPE_CTP;
        } else {
            UMQ_UB_TRANS_MODE = ub_trans_mode::RC_TP;
            UMQ_UB_TP_MODE = UMQ_TM_RC;
            UMQ_UB_TP_TYPE = UMQ_TP_TYPE_RTP;
        }
        UBS_VLOG_INFO("Current ub trans mode");
    }

    if (GS::GetEnvAndValidate(ENV_UMQ_BLOCK_TYPE, strEnvValue)) {
        IO_BLOCK_TYPE = BlockTypeFromStr(strEnvValue);
    } else {
        IO_BLOCK_TYPE = DefaultBlockTypeCheck();
    }

    return UBS_OK;
}

Result UmqSetting::VerifySetting() noexcept
{
    auto &validator = Validator::Instance();

    // UMQ_MEM_POOL_MAX_SIZE_MB MAX
    if (!validator.Validate(ENV_UMQ_MEM_POOL_MAX_SIZE, (int64_t)UMQ_MEM_POOL_MAX_SIZE_MB, "ubsocket_pool_max_size")) {
        UBS_SLOG_ERR(validator.LastErrMsg());
        return UBS_INVALID_PARAM;
    }
    // UMQ_MEM_POOL_MAX_SIZE_MB MIN
    if (UMQ_MEM_POOL_MAX_SIZE_MB < UMQ_MEM_POOL_INIT_SIZE_MB + UMQ_MEM_MIN_EXPAND_SIZE_MB) {
        UBS_VLOG_ERR("UBSOCKET_POOL_MAX_SIZE(%ld) is smaller than UBSOCKET_POOL_INITIAL_SIZE(%ld) + 64M.\n",
                     UMQ_MEM_POOL_MAX_SIZE_MB, UMQ_MEM_POOL_INIT_SIZE_MB);
        return UBS_INVALID_PARAM;
    }
    UBS_VLOG_INFO("UBSOCKET_POOL_MAX_SIZE is to set: %ld MB", UMQ_MEM_POOL_MAX_SIZE_MB);

    // Sanity check: 4 * UBS_RX_DEPTH must not exceed 4K SC per-sc block count.
    // In multi-level size_class mode, init memory is divided equally among size classes.
    // per_sc_block_count_4k = per_level_total / base_block_size (conservative, ignoring header overhead).
    // If rx prefill exhausts all 4K SC blocks, other modules (e.g. urpc) have no blocks available.
    {
        uint64_t init_size_bytes = UMQ_MEM_POOL_INIT_SIZE_MB * 1024 * 1024;
        uint64_t base_block_bytes = BlockSizeToBytes(UMQ_POOL_BASE_BLOCK_SIZE);
        uint64_t per_level_total = init_size_bytes / UMQ_SIZE_CLASS_COUNT;
        uint64_t per_sc_block_count_4k = per_level_total / base_block_bytes;
        uint64_t rx_prefill_blocks = 4ULL * GlobalSetting::UBS_RX_DEPTH;
        if (rx_prefill_blocks > per_sc_block_count_4k) {
            UBS_VLOG_ERR("UBSOCKET_RX_DEPTH(%u) config error: 4*UBSOCKET_RX_DEPTH(%llu) > 4K SC per-sc block count(%llu), please decrease UBSOCKET_RX_DEPTH or increase UBSOCKET_POOL_INITIAL_SIZE, "
                         "init_size=%lluMB, size_class_count=%u, base_block_size=%llu\n",
                         GlobalSetting::UBS_RX_DEPTH, (unsigned long long)rx_prefill_blocks,
                         (unsigned long long)per_sc_block_count_4k,
                         (unsigned long long)UMQ_MEM_POOL_INIT_SIZE_MB, UMQ_SIZE_CLASS_COUNT,
                         (unsigned long long)base_block_bytes);
            return UBS_INVALID_PARAM;
        }
    }

    return UBS_OK;
}

Result UmqSetting::Init() noexcept
{
    AddRules();
    auto result = LoadEnv();
    if (result != UBS_OK) {
        UBS_VLOG_ERR("initialize failed as options are invalid");
        return result;
    }

    result = VerifySetting();
    if (result != UBS_OK) {
        UBS_VLOG_ERR("initialize failed as options are invalid");
        errno = EINVAL;
        return result;
    }

    UBS_VLOG_INFO("IO_BLOCK_TYPE=%u, POOL_BASE=%u, SIZE_CLASS_STEP_MULTIPLIER=%u, SIZE_CLASS_COUNT=%u, LAZY_INIT_THRESHOLD=%llu",
                  static_cast<uint32_t>(IO_BLOCK_TYPE), static_cast<uint32_t>(UMQ_POOL_BASE_BLOCK_SIZE),
                  UMQ_SIZE_CLASS_STEP_MULTIPLIER, GetSizeClassCount(),
                  (unsigned long long)UMQ_LAZY_INIT_BLOCK_SIZE_THRESHOLD);

    return result;
}

uint64_t UmqSetting::BlockSizeToBytes(umq_buf_block_size_t block_type) noexcept
{
    switch (block_type) {
        case BLOCK_SIZE_4K:
            return SIZE_4K;
        case BLOCK_SIZE_8K:
            return SIZE_8K;
        case BLOCK_SIZE_16K:
            return SIZE_16K;
        case BLOCK_SIZE_32K:
            return SIZE_32K;
        case BLOCK_SIZE_64K:
            return SIZE_64K;
        case BLOCK_SIZE_128K:
            return SIZE_128K;
        case BLOCK_SIZE_256K:
            return SIZE_256K;
        case BLOCK_SIZE_512K:
            return SIZE_512K;
        case BLOCK_SIZE_1M:
            return SIZE_1M;
        default:
            return SIZE_4K;
    }
}

uint32_t UmqSetting::GetSizeClassCount() noexcept
{
    return UMQ_SIZE_CLASS_COUNT;
}

uint32_t UmqSetting::GetIOBufSizeByClass(uint32_t sc) noexcept
{
    uint64_t base = BlockSizeToBytes(UMQ_POOL_BASE_BLOCK_SIZE);
    uint32_t mult = UMQ_SIZE_CLASS_STEP_MULTIPLIER;
    uint32_t mult_pow = 0;
    while ((1U << mult_pow) < mult)
        mult_pow++;
    uint64_t block_size = base << (sc * mult_pow);
    if (block_size > SIZE_1M)
        block_size = SIZE_1M;
    return static_cast<uint32_t>(block_size - IOBUF_DIFF);
}

uint32_t UmqSetting::GetIOBufSize() noexcept
{
    return GetIOBufSizeByClass(0);
}

uint32_t UmqSetting::GetSizeClassByDataSize(uint32_t data_size) noexcept
{
    uint64_t base = BlockSizeToBytes(UMQ_POOL_BASE_BLOCK_SIZE);
    uint32_t mult = UMQ_SIZE_CLASS_STEP_MULTIPLIER;
    uint32_t count = GetSizeClassCount();
    uint64_t block_size = base;
    for (uint32_t sc = 0; sc < count; sc++) {
        if (data_size <= block_size - IOBUF_DIFF)
            return sc;
        block_size *= mult;
    }
    return count - 1;
}

void UmqSetting::GetRXBufCountsByClass(uint32_t total, uint32_t *counts, uint32_t count_size) noexcept
{
    memset(counts, 0, sizeof(uint32_t) * count_size);
    if (count_size > 0) {
        counts[0] = total;
    }
}

void UmqSetting::CountBufByClass(umq_buf_t **buf, int buf_num, uint32_t *counts, uint32_t count_size) noexcept
{
    memset(counts, 0, sizeof(uint32_t) * count_size);
    for (int i = 0; i < buf_num; i++) {
        uint32_t sc = GetSizeClassByDataSize(buf[i]->data_size);
        if (sc < count_size)
            counts[sc]++;
    }
}

umq_buf_t *UmqSetting::MergeBufLists(umq_buf_t **lists, uint32_t *counts, uint32_t count_size) noexcept
{
    umq_buf_t *head = nullptr;
    umq_buf_t *tail = nullptr;
    for (uint32_t sc = 0; sc < count_size; sc++) {
        if (lists[sc] == nullptr)
            continue;
        umq_buf_t *list_tail = lists[sc];
        while (QBUF_LIST_NEXT(list_tail) != nullptr)
            list_tail = QBUF_LIST_NEXT(list_tail);
        if (head == nullptr) {
            head = lists[sc];
        } else {
            QBUF_LIST_NEXT(tail) = lists[sc];
        }
        tail = list_tail;
    }
    return head;
}

uint64_t UmqSetting::FloorMask() noexcept
{
    return BlockSizeToBytes(UMQ_POOL_BASE_BLOCK_SIZE) - MASK_DIFF;
}

umq_buf_block_size_t UmqSetting::DefaultBlockTypeCheck() noexcept
{
    if (UMQ_UB_TRANS_MODE == ub_trans_mode::RM_CTP || UMQ_UB_TRANS_MODE == ub_trans_mode::RC_CTP) {
        return BLOCK_SIZE_4K;
    }
    return BLOCK_SIZE_4K;
}

umq_buf_block_size_t UmqSetting::BlockTypeFromStr(const std::string &typeStr) noexcept
{
    if (typeStr == LARGE_QBUF_BLOCK_TYPE) {
        return BLOCK_SIZE_64K;
    }
    return DefaultBlockTypeCheck();
}

umq_tiny_buf_block_size_t UmqSetting::TinyBlockSizeFromStr(const std::string &typeStr) noexcept
{
    if (typeStr == "512") {
        return TINY_BLOCK_SIZE_512;
    } else if (typeStr == "1024" || typeStr == "1K") {
        return TINY_BLOCK_SIZE_1K;
    } else if (typeStr == "2048" || typeStr == "2K") {
        return TINY_BLOCK_SIZE_2K;
    } else if (typeStr == "4096" || typeStr == "4K") {
        return TINY_BLOCK_SIZE_4K;
    } else if (typeStr == "8192" || typeStr == "8K") {
        return TINY_BLOCK_SIZE_8K;
    }
    return TINY_BLOCK_SIZE_1K;
}

umq_trans_mode_t UmqSetting::TransModeFromStr(const std::string &typeStr) noexcept
{
    return UMQ_TRANS_MODE_IB_PLUS;
}

dev_schedule_policy UmqSetting::SchedulePolicyFromStr(const std::string &typeStr) noexcept
{
    if (typeStr == ROUND_ROBIN_DEV_SCHEDULE_POLICY) {
        return ROUND_ROBIN;
    } else if (typeStr == CPU_AFFINITY_DEV_SCHEDULE_POLICY) {
        return CPU_AFFINITY;
    } else if (typeStr == CPU_AFFINITY_PRIORITY_DEV_SCHEDULE_POLICY) {
        return CPU_AFFINITY_PRIORITY;
    }
    // 如果字符串不匹配，返回默认值
    return CPU_AFFINITY_PRIORITY;
}
} // namespace umq
} // namespace ubs
} // namespace ock
