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

#include "umq_tp_wait_queue.h"
#include "umq_tx_helper.h"

namespace ock {
namespace ubs {
namespace umq {

int UmqTpWaitQueue::Enqueue(const SocketPtr &sock)
{
    if (sock == nullptr) {
        UBS_VLOG_WARN("Sock is null, no need to wait jetty resource.\n");
        return UBS_ERROR;
    }
    UmqSocketPtr umqSock = RefConvert<Socket, UmqSocket>(sock);
    if (umqSock->TryAcquireForWaiting()) {
        if (Push(sock)) {
            return UBS_OK;
        } else {
            umqSock->ResetToIdle();
            return UBS_ERROR;
        }
    }

    return UBS_OK;
}

int UmqTpWaitQueue::TryWakeupOne()
{
    SocketPtr sock = nullptr;
    if (Empty()) {
        UBS_VLOG_DEBUG("[Debug] umq tp wait queue is empty.\n");
        return UBS_OK;
    }
    if (!Pop(sock)) {
        UBS_VLOG_ERR("Failed to wake up socket for available jetty.\n");
        return UBS_ERROR;
    }

    // optimize：sock状态更改为等待资源，并唤醒
    UmqSocketPtr umqSock = RefConvert<Socket, UmqSocket>(sock);
    umqSock->ResetToIdle();
    if (!umqSock->RxQueueEmpty()) {
        umqSock->NotifyReadable(true);
    } else {
        umqSock->NotifyWritable();
    }
    UBS_VLOG_DEBUG("[Debug] umq tp wait queue wake up socket fd: %d.\n", sock->raw_socket_);
    return UBS_OK;
}

uint32_t UmqTpWaitQueue::WakeUp(uint32_t wakeUpNum)
{
    if (wakeUpNum > UmqSetting::UMQ_TP_POOL_SIZE) {
        return 0;
    }
    std::vector<SocketPtr> wakeUpBatch(wakeUpNum);
    auto count = MultiPop(wakeUpBatch.data(), wakeUpNum);
    for (uint32_t i = 0; i < count; ++i) {
        SocketPtr sock = wakeUpBatch[i];
        // optimize：sock状态更改为等待资源，并唤醒
        UmqSocketPtr umqSock = RefConvert<Socket, UmqSocket>(sock);
        umqSock->ResetToIdle();
        if (!umqSock->RxQueueEmpty()) {
            umqSock->NotifyReadable(true);
        } else {
            umqSock->NotifyWritable();
        }
        UBS_VLOG_DEBUG("[Debug] umq tp wait queue wake up socket fd: %d.\n", sock->raw_socket_);
    }
    return static_cast<uint32_t>(count);
}

} // namespace umq
} // namespace ubs
} // namespace ock
