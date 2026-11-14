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
#ifndef UBS_COMM_URMA_FC_EVENT_ADAPTER_H
#define UBS_COMM_URMA_FC_EVENT_ADAPTER_H

#include <cstdint>

namespace ock {
namespace ubs {
namespace urma {

/*
 * 流控事件适配器: fc/ 内唯一允许感知宿主 socket/事件层的组件。
 * 把 RxCreditLimiter 的通用 drain/notify 回调落到具体实现:
 *  - drain: 按 (fd, identity) 定位 UrmaSocket 与 UrmaRxOps, 排空其 parked READ 链;
 *  - notify: 通知读侧 (EPOLL 模式)。
 * Init 在 UrmaBackend::Init 中、poller set 就绪后调用一次; UnInit 在停 poller 之后调用。
 */
class FcEventAdapter {
public:
    static void Init() noexcept;
    static void UnInit() noexcept;

    static bool DrainHook(int fd, uint64_t identity) noexcept;
    static int NotifyHook(int fd) noexcept;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_EVENT_ADAPTER_H
