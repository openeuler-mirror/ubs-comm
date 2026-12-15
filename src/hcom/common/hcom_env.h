/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
 
 * ubs-hcom is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#ifndef OCK_HCOM_ENV_H
#define OCK_HCOM_ENV_H

#include "net_common.h"

namespace ock {
namespace hcom {

class HcomEnv {
public:
    // 双边inline阈值，inline上限和网卡有关（一般256Bytes），超出网卡上限的话，创建QP时会报错，如果设置太大在创建QP时提醒用户
    static inline uint32_t InlineThreshold()
    {
        static long threshold = []() {
            auto value = NetFunc::NN_GetLongEnv("HCOM_INLINE_THRESHOLD", 0, UINT32_MAX, 0);
            NN_LOG_INFO("Inline threshold is: " << value);
            return static_cast<long>(value);
        }();
        return threshold;
    }

    // 双边rndv阈值，默认是UINT32_MAX，用户不设置默认不开启
    static inline uint32_t RndvThreshold()
    {
        static long threshold = []() {
            auto value = NetFunc::NN_GetLongEnv("HCOM_RNDV_THRESHOLD", 0, UINT32_MAX, UINT32_MAX);
            NN_LOG_INFO("Rndv Threshold is: " << value);
            return static_cast<long>(value);
        }();
        return threshold;
    }

    // 是否给心跳分配独立 QP/CQ 与独立轮询线程（仅 RDMA 生效），默认开启。
    // 设 HCOM_DEDICATED_HB_QP=0 可临时回到单 QP 心跳；OOB 握手中的心跳 QP 信息交换由 ConnectHeader.reserve 能力位
    // 协商（客户端置位、服务端以 OK_WITH_HB_QP 回告），因此两端开关不一致或对端不支持时会自动回退到主 QP。
    static inline bool DedicatedHeartbeatQp()
    {
        static long enabled = []() {
            auto value = NetFunc::NN_GetLongEnv("HCOM_DEDICATED_HB_QP", 0, 1, 1);
            NN_LOG_INFO("Dedicated heartbeat QP is: " << value);
            return static_cast<long>(value);
        }();
        return enabled != 0;
    }
};

} // namespace hcom
} // namespace ock

#endif