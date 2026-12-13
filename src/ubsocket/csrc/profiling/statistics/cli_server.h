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

#ifndef UBS_COMM_CLI_SERVER_H
#define UBS_COMM_CLI_SERVER_H

#include <sys/epoll.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace ock {
namespace ubs {

struct CLIControlHeader;
struct CLIDelayHeader;
class CLIMessageBuffer;

class CLIServer final {
public:
    static void Start();
    static void Stop();

private:
    CLIServer();
    ~CLIServer();

    void InitSocket();
    int InternalEpollEnable();
    void CloseDescriptors() noexcept;
    void StopWorker();
    void Poll();
    void ProcessEpollEvents(const epoll_event *events, int eventCount);
    void Process(uint32_t events);
    void ProcessStatRequest(int fd, CLIMessageBuffer &msg, CLIControlHeader &header);
    void ProcessIobufRequest(int fd, CLIControlHeader header);
    void ProcessDelayRequest(int fd, CLIMessageBuffer &msg, CLIControlHeader header);
    void DealDelayOperation(CLIDelayHeader &delayHeader, std::string &trace, CLIControlHeader header);
    void WakeupEpoll();
    void AckWakeupEpoll();

    static std::atomic<CLIServer *> instance_;
    std::atomic<bool> running_{true};
    std::mutex stop_mutex_;
    std::mutex request_mutex_;
    int request_fd_ = -1;
    int uds_fd_ = -1;
    int epoll_fd_ = -1;
    int wakeup_fd_ = -1;
    std::thread event_loop_;
};

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_CLI_SERVER_H
