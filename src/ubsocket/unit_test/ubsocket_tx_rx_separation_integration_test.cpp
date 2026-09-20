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

/* Issue 7: E2E separation integration test.
 * Verifies multi-component interaction scenarios requiring the full
 * TX→pending→RX drain path to be wired end-to-end. */

#include <gtest/gtest.h>
#include <mockcpp/mockcpp.hpp>

#include <atomic>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "ubsocket_event_epoll.h"
#include "ubsocket_global_setting.h"
#include "ubsocket_lock.h"
#include "ubsocket_set.h"
#include "ubsocket_tx_cqe_poller.h"
#include "umq_share_jfr_epoll_runner_ops.h"
#include "umq_socket.h"
#include "under_api/dl_libc_api.h"

using namespace ock::ubs;
using namespace ock::ubs::umq;

class TxRxSeparationIntegrationTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        GlobalSetting::UBS_MONITOR_ENABLE = false;
        GlobalSetting::UBS_ENABLE_SHARE_JFR = false;
        GlobalSetting::UBS_TX_RX_SEPARATED = true;
        GlobalSetting::UBS_TX_UNIFIED_POLL_ENABLED = false;
        LibcApi::close_ptr = ::close;
        LibcApi::read_ptr = ::read;

        auto &poller = TxCqePoller::Instance();
        poller.started_.store(false, std::memory_order_release);
        poller.shutdown_.store(false, std::memory_order_release);
        poller.stopped_.store(false, std::memory_order_relaxed);
        if (poller.mutex_ == nullptr) {
            poller.mutex_ = LockRegistry::LOCK_OPS.create(LT_EXCLUSIVE);
        }
    }

    void TearDown() override
    {
        auto &poller = TxCqePoller::Instance();
        if (poller.started_.load(std::memory_order_acquire)) {
            poller.Stop();
        }
        poller.shutdown_.store(false, std::memory_order_relaxed);
        poller.started_.store(false, std::memory_order_relaxed);
        if (poller.mutex_ != nullptr) {
            LockRegistry::LOCK_OPS.destroy(poller.mutex_);
            poller.mutex_ = nullptr;
        }
        poller.stopped_.store(true, std::memory_order_relaxed);
        LibcApi::close_ptr = nullptr;
        LibcApi::read_ptr = nullptr;

        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        GlobalSetting::UBS_TX_RX_SEPARATED = true;
        errno = 0;
    }
};

// ==================== Timer adaptation cycle ====================

TEST_F(TxRxSeparationIntegrationTest, TimerNoAdaptation_StaysAtFastPeriod)
{
    auto &poller = TxCqePoller::Instance();
    /* Disable adaptive switching so background RunInThread doesn't downgrade
     * the timer to SLOW before we read it. */
    GlobalSetting::UBS_TX_POLLER_SLOW_SWITCH_ENABLED = false;
    ASSERT_EQ(poller.Start(), 0);

    const long fastNs = static_cast<long>(GlobalSetting::UBS_TX_TIMER_INTERVAL_US) * 1000LL;
    struct itimerspec curr;
    timerfd_gettime(poller.timer_fd_, &curr);
    EXPECT_EQ(curr.it_interval.tv_nsec, fastNs);

    poller.active_count_.fetch_add(1, std::memory_order_relaxed);
    usleep(10'000);
    timerfd_gettime(poller.timer_fd_, &curr);
    EXPECT_EQ(curr.it_interval.tv_nsec, fastNs);

    poller.active_count_.fetch_sub(1, std::memory_order_relaxed);
    usleep(10'000);
    timerfd_gettime(poller.timer_fd_, &curr);
    EXPECT_EQ(curr.it_interval.tv_nsec, fastNs);

    poller.Stop();
    GlobalSetting::UBS_TX_POLLER_SLOW_SWITCH_ENABLED = true;
}
