/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of the Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>
#include <sys/mman.h>

#include "common/ubsocket_setting_validator.h"
#include "iobuf/shrink_allocator/gc/ubsocket_alloc_fixed_size_gc.h"
#include "iobuf/shrink_allocator/pool/ubsocket_alloc_fixed_size_shrink_state.h"
#include "iobuf/shrink_allocator/tc/ubsocket_alloc_fixed_size_tc.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size.h"
#include "urma_backend.h"
#include <mockcpp/mockcpp.hpp>

namespace ock::ubs::urma {

inline auto StartupSettingRefs()
{
    return std::tie(
        UrmaSetting::UBS_DEV_NAME,
        UrmaSetting::UBS_DEV_EID_INDEX,
        UrmaSetting::UBS_EPOLL_MODE,
        UrmaSetting::UBS_POLLER_COUNT,
        UrmaSetting::UBS_POLLER_CQ_DEPTH,
        UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB,
        UrmaSetting::UBS_LINK_PRIORITY,
        UrmaSetting::UBS_INLINE_DATA_THRESHOLD,
        UrmaSetting::UBS_TX_PLAN_MODE,
        UrmaSetting::UBS_WRITE_LARGE_THRESHOLD,
        UrmaSetting::UBS_WRITE_SMALL_THRESHOLD,
        UrmaSetting::UBS_COMPOSE_MAX_SEND_BUF_UNITS,
        UrmaSetting::UBS_COMPOSE_MAX_LARGE_64K_UNITS,
        UrmaSetting::UBS_TX_MERGE_MAX_IOVCNT,
        UrmaSetting::UBS_RX_MAX_IN_FLIGHT,
        UrmaSetting::UBS_FLOW_CONTROL,
        UrmaSetting::UBS_BUF_INIT_SIZE_MB,
        UrmaSetting::UBS_BUF_DIRECT_INIT_SIZE_MB,
        UrmaSetting::UBS_BUF_SHRINK_MODE,
        UrmaSetting::UBS_JETTY_POOL_SHARED_TX_COUNT,
        UrmaSetting::UBS_JETTY_POOL_MODE,
        UrmaSetting::UBS_JETTY_POOL_SHARED_RX_COUNT,
        UrmaSetting::UBS_CTRL_CHANNEL_MODE);
}

inline auto SaveStartupSettings()
{
    return std::apply([](const auto &...values) { return std::make_tuple(values...); }, StartupSettingRefs());
}

class UrmaPoolStartupTest : public testing::Test {
protected:
    void SetUp() override
    {
        for (size_t i = 0; i < ENV_COUNT; ++i) {
            if (const char *value = std::getenv(ENV_NAMES[i]); value != nullptr) {
                savedEnv_[i] = value;
            }
        }
        registerSegCount_ = 0;
        registerAttempts_ = 0;
        failedRegistration_ = 0;
        registeredSegments_.clear();
        unregisterCalls_.clear();
    }

    void TearDown() override
    {
        RestoreStartupState();
        GlobalMockObject::verify();
    }

    void RestoreStartupState()
    {
        backend_.UnInitIoBufPool();
        g_zcopy_allocator = originalAllocator_;
        backend_.context_pool_ = nullptr;
        UrmaApi::urma_register_seg_ptr = originalRegisterSeg_;
        UrmaApi::urma_unregister_seg_ptr = originalUnregisterSeg_;
        UrmaApi::urma_delete_context_ptr = originalDeleteContext_;
        for (size_t i = 0; i < ENV_COUNT; ++i) {
            if (savedEnv_[i]) {
                EXPECT_EQ(0, setenv(ENV_NAMES[i], savedEnv_[i]->c_str(), 1));
            } else {
                EXPECT_EQ(0, unsetenv(ENV_NAMES[i]));
            }
        }
        StartupSettingRefs() = originalSettings_;
        Validator::Instance() = originalValidator_;
    }

    void PreparePool(const char *shrinkMode, const char *miniSizeMb, const char *directSizeMb, uint64_t blockBytes)
    {
        ASSERT_EQ(0, setenv(ENV_NAMES[0], shrinkMode, 1));
        ASSERT_EQ(0, setenv(ENV_NAMES[1], miniSizeMb, 1));
        ASSERT_EQ(0, setenv(ENV_NAMES[2], directSizeMb, 1));
        UrmaSetting::Init();
        expectedSegBytes_ = blockBytes;
        UrmaApi::urma_register_seg_ptr = MockRegisterSeg;
        UrmaApi::urma_unregister_seg_ptr = MockUnregisterSeg;
        UrmaApi::urma_delete_context_ptr = MockDeleteContext;

        auto device = MakeRef<UrmaDevice>("test_dev", "/sys/test", urma_device_attr_t{});
        ASSERT_NE(nullptr, device.Get());
        auto context = MakeRef<UrmaContext>(&rawContext_, device, urma_eid_info_t{});
        ASSERT_NE(nullptr, context.Get());
        context->context_id_ = 7;
        backend_.context_pool_ = MakeRef<UrmaContextPool>();
        ASSERT_NE(nullptr, backend_.context_pool_.Get());
        backend_.context_pool_->contexts_.emplace(std::make_pair("test_dev", 0), context);
    }

    void InitPool(const char *shrinkMode, const char *miniSizeMb, const char *directSizeMb, uint64_t blockBytes)
    {
        ASSERT_NO_FATAL_FAILURE(PreparePool(shrinkMode, miniSizeMb, directSizeMb, blockBytes));
        ASSERT_EQ(UBS_OK, backend_.InitIoBufPool());
        ASSERT_NE(nullptr, backend_.io_buff_pool_.Get());
    }

    UrmaBackend backend_;
    inline static uint32_t registerSegCount_ = 0;
    inline static uint32_t registerAttempts_ = 0;
    inline static uint32_t failedRegistration_ = 0;
    inline static std::deque<urma_target_seg_t> registeredSegments_;
    inline static std::vector<urma_target_seg_t *> unregisterCalls_;

    void ExpectAllSegmentsUnregistered()
    {
        std::vector<urma_target_seg_t *> expected;
        for (auto &segment : registeredSegments_) {
            expected.push_back(&segment);
        }
        ASSERT_EQ(expected.size(), unregisterCalls_.size());
        EXPECT_TRUE(std::is_permutation(expected.begin(), expected.end(), unregisterCalls_.begin()));
    }

private:
    static urma_target_seg_t *MockRegisterSeg(urma_context_t *context, urma_seg_cfg_t *cfg)
    {
        ++registerAttempts_;
        if (cfg == nullptr || cfg->len != expectedSegBytes_ || registerAttempts_ == failedRegistration_) {
            return nullptr;
        }
        ++registerSegCount_;
        auto &segment = registeredSegments_.emplace_back();
        segment.urma_ctx = context;
        segment.mva = cfg->va;
        return &segment;
    }

    static urma_status_t MockUnregisterSeg(urma_target_seg_t *segment)
    {
        unregisterCalls_.push_back(segment);
        return URMA_SUCCESS;
    }

    static urma_status_t MockDeleteContext(urma_context_t *)
    {
        return URMA_SUCCESS;
    }

    static constexpr size_t ENV_COUNT = 3;
    static constexpr const char *ENV_NAMES[ENV_COUNT] = {
        "UBS_BUF_SHRINK_ENABLE", "UBS_BUF_INIT_SIZE_MB", "UBS_BUF_DIRECT_INIT_SIZE_MB"
    };
    inline static uint64_t expectedSegBytes_ = 0;
    decltype(SaveStartupSettings()) originalSettings_ = SaveStartupSettings();
    Validator originalValidator_ = Validator::Instance();
    std::optional<std::string> savedEnv_[ENV_COUNT];
    urma_context_t rawContext_{};
    decltype(UrmaApi::urma_register_seg_ptr) originalRegisterSeg_ = UrmaApi::urma_register_seg_ptr;
    decltype(UrmaApi::urma_unregister_seg_ptr) originalUnregisterSeg_ = UrmaApi::urma_unregister_seg_ptr;
    decltype(UrmaApi::urma_delete_context_ptr) originalDeleteContext_ = UrmaApi::urma_delete_context_ptr;
    UbsZeroCopyAllocator *originalAllocator_ = g_zcopy_allocator;
};

} // namespace ock::ubs::urma

using namespace ock::ubs;
using ock::ubs::urma::BufShrinkMode;
using ock::ubs::urma::SaveStartupSettings;
using ock::ubs::urma::UrmaPoolStartupTest;
using ock::ubs::urma::UrmaSetting;
namespace shrink = ock::ubs::shrink_allocator;

namespace {
uint32_t g_madviseCalls = 0;

int MockMadviseFail(void *, size_t, int)
{
    ++g_madviseCalls;
    errno = EOPNOTSUPP;
    return -1;
}

shrink_allocator::FixedAllocatorOptions MakeValidShrinkOptions()
{
    shrink_allocator::FixedAllocatorOptions options;
    options.pool_space_size_gb = 2;
    options.block_size_mb = 8;
    options.init_size_mb = 8;
    options.init_direct_size_mb = 8;
    options.mini_block_size_kb = 64;
    options.batch_size = 16;
    options.expanded_callback = [](uintptr_t, uint64_t, uint32_t) { return UBS_OK; };
    return options;
}

constexpr uint32_t RETRY_LIMIT = 64;
constexpr uint32_t REPLENISH_ROUND = 32;
constexpr uint16_t MINI_BATCH = 16;
thread_local shrink::FixedMiniBlock *g_retryBatch = nullptr;
thread_local uint32_t g_retryRequests = 0;

ock::ubs::Result ReplenishMiniOnRequest(shrink::FixedGlobalCache &gc, shrink::ExpandWait wait)
{
    EXPECT_EQ(shrink::ExpandWait::Async, wait);
    if (++g_retryRequests == REPLENISH_ROUND) {
        gc.BatchFree(g_retryBatch, MINI_BATCH);
        g_retryBatch = nullptr;
    }
    return UBS_OK;
}
}

TEST_F(UrmaPoolStartupTest, TC_brpc_func_Init_001)
{
    ASSERT_NO_FATAL_FAILURE(InitPool("1", "256", "64", 8U * SIZE_1M));
    ASSERT_TRUE(backend_.io_buff_pool_->shrink_enabled());

    shrink_allocator::FixedPoolDumpData snapshot;
    ASSERT_TRUE(backend_.io_buff_pool_->shrink_allocator_->DfxCollectDumpData(snapshot));
    EXPECT_EQ(32U, snapshot.miniResident);
    EXPECT_EQ(8U, snapshot.dirResident);
    EXPECT_EQ(8U * SIZE_1M, snapshot.blockBytes);
    EXPECT_EQ(40U, snapshot.blocksCut);
    EXPECT_EQ(static_cast<uint64_t>(UrmaSetting::UBS_BUF_POOL_SPACE_SIZE) * SIZE_1K * SIZE_1M /
                  snapshot.blockBytes, snapshot.slots);
    EXPECT_EQ(40U, registerSegCount_);
}

TEST_F(UrmaPoolStartupTest, TC_brpc_func_Init_002)
{
    ASSERT_NO_FATAL_FAILURE(InitPool("0", "256", "64", 16U * SIZE_1M));
    auto *pool = backend_.io_buff_pool_.Get();
    ASSERT_FALSE(pool->shrink_enabled());
    const auto &gc = pool->fixed_allocator_.gc_;
    ASSERT_NE(nullptr, gc.Get());
    EXPECT_EQ(16U * SIZE_1M, pool->get_block_size());
    EXPECT_EQ(16U, gc->tc_alloc_blocks_.size());
    EXPECT_EQ(4U, gc->direct_alloc_blocks_.size());
    EXPECT_EQ(20U, registerSegCount_);
}

TEST_F(UrmaPoolStartupTest, TC_brpc_func_Init_003)
{
    ASSERT_EQ(0, setenv("UBS_BUF_SHRINK_ENABLE", "0", 1));
    UrmaSetting::Init();
    EXPECT_EQ(BufShrinkMode::DISABLED, UrmaSetting::UBS_BUF_SHRINK_MODE);

    ASSERT_EQ(0, setenv("UBS_BUF_SHRINK_ENABLE", "1", 1));
    UrmaSetting::Init();
    EXPECT_EQ(BufShrinkMode::ENABLED, UrmaSetting::UBS_BUF_SHRINK_MODE);

    ASSERT_EQ(0, unsetenv("UBS_BUF_SHRINK_ENABLE"));
    UrmaSetting::Init();
    EXPECT_EQ(BufShrinkMode::ENABLED, UrmaSetting::UBS_BUF_SHRINK_MODE);

    ASSERT_EQ(0, setenv("UBS_BUF_SHRINK_ENABLE", "abc", 1));
    UrmaSetting::Init();
    EXPECT_EQ(BufShrinkMode::ENABLED, UrmaSetting::UBS_BUF_SHRINK_MODE);

    ASSERT_EQ(0, setenv("UBS_BUF_SHRINK_ENABLE", "2", 1));
    UrmaSetting::Init();
    EXPECT_EQ(BufShrinkMode::ENABLED, UrmaSetting::UBS_BUF_SHRINK_MODE);
}

TEST_F(UrmaPoolStartupTest, TC_brpc_func_Init_004)
{
    ASSERT_NO_FATAL_FAILURE(InitPool("1", "201", "50", 8U * SIZE_1M));

    EXPECT_EQ(201U, UrmaSetting::UBS_BUF_INIT_SIZE_MB);
    EXPECT_EQ(50U, UrmaSetting::UBS_BUF_DIRECT_INIT_SIZE_MB);
    const auto &options = backend_.io_buff_pool_->shrink_allocator_->gc_->options_;
    EXPECT_EQ(208U, options.init_size_mb);
    EXPECT_EQ(56U, options.init_direct_size_mb);
    shrink_allocator::FixedPoolDumpData snapshot;
    ASSERT_TRUE(backend_.io_buff_pool_->shrink_allocator_->DfxCollectDumpData(snapshot));
    EXPECT_EQ(26U, snapshot.miniResident);
    EXPECT_EQ(7U, snapshot.dirResident);
    EXPECT_EQ(33U, snapshot.blocksCut);
    EXPECT_EQ(33U, registerSegCount_);
}

TEST_F(UrmaPoolStartupTest, TC_brpc_func_Init_003_ParseDiagnostics)
{
    struct Scenario {
        const char *value;
        const char *diagnostic;
    };
    for (const auto &scenario : {
             Scenario{nullptr, nullptr},
             Scenario{"abc", "Invalid value for UBS_BUF_SHRINK_ENABLE: abc, should be an integer"},
             Scenario{"2", "Invalid value for 'UBS_BUF_SHRINK_ENABLE', should be between 0 and 1"},
         }) {
        SCOPED_TRACE(scenario.value == nullptr ? "unset" : scenario.value);
        if (scenario.value == nullptr) {
            ASSERT_EQ(0, unsetenv("UBS_BUF_SHRINK_ENABLE"));
        } else {
            ASSERT_EQ(0, setenv("UBS_BUF_SHRINK_ENABLE", scenario.value, 1));
        }
        UrmaSetting::UBS_BUF_SHRINK_MODE = BufShrinkMode::DISABLED;
        testing::internal::CaptureStdout();
        UrmaSetting::Init();
        const auto logs = testing::internal::GetCapturedStdout();
        EXPECT_EQ(BufShrinkMode::DISABLED, UrmaSetting::UBS_BUF_SHRINK_MODE);
        if (scenario.diagnostic != nullptr) {
            EXPECT_NE(std::string::npos, logs.find(scenario.diagnostic)) << logs;
        } else {
            EXPECT_EQ(std::string::npos, logs.find("Invalid value for UBS_BUF_SHRINK_ENABLE")) << logs;
            EXPECT_EQ(std::string::npos, logs.find("Invalid value for 'UBS_BUF_SHRINK_ENABLE'")) << logs;
        }
    }
}

TEST_F(UrmaPoolStartupTest, TC_brpc_func_Init_003_ParseBoundaryDiagnostics)
{
    struct Scenario {
        const char *value;
        const char *diagnostic;
    };
    for (const auto &scenario : {
             Scenario{"-1", "Invalid value for 'UBS_BUF_SHRINK_ENABLE', should be between 0 and 1"},
             Scenario{"", "Invalid value for UBS_BUF_SHRINK_ENABLE"},
             Scenario{"9223372036854775808", "Invalid value for UBS_BUF_SHRINK_ENABLE"},
         }) {
        SCOPED_TRACE(scenario.value);
        ASSERT_EQ(0, setenv("UBS_BUF_SHRINK_ENABLE", scenario.value, 1));
        UrmaSetting::UBS_BUF_SHRINK_MODE = BufShrinkMode::DISABLED;
        testing::internal::CaptureStdout();
        UrmaSetting::Init();
        const auto logs = testing::internal::GetCapturedStdout();
        EXPECT_EQ(BufShrinkMode::DISABLED, UrmaSetting::UBS_BUF_SHRINK_MODE);
        EXPECT_NE(std::string::npos, logs.find(scenario.diagnostic)) << logs;
    }
}

TEST_F(UrmaPoolStartupTest, TC_brpc_func_Init_005)
{
    ASSERT_NO_FATAL_FAILURE(InitPool("1", "1", "1", 8U * SIZE_1M));

    shrink_allocator::FixedPoolDumpData snapshot;
    ASSERT_TRUE(backend_.io_buff_pool_->shrink_allocator_->DfxCollectDumpData(snapshot));
    EXPECT_EQ(1U, snapshot.miniResident);
    EXPECT_EQ(1U, snapshot.dirResident);
    EXPECT_EQ(2U, snapshot.blocksCut);
    EXPECT_EQ(2U, registerSegCount_);
}

TEST_F(UrmaPoolStartupTest, TC_brpc_func_Init_006)
{
    ASSERT_NO_FATAL_FAILURE(PreparePool("1", "32768", "8", 8U * SIZE_1M));
    testing::internal::CaptureStdout();
    const auto result = backend_.InitIoBufPool();
    const auto logs = testing::internal::GetCapturedStdout();

    EXPECT_EQ(UBS_ERROR, result);
    EXPECT_EQ(nullptr, backend_.io_buff_pool_.Get());
    EXPECT_EQ(0U, registerSegCount_);
    EXPECT_NE(std::string::npos,
              logs.find("exceed space size " + std::to_string(UrmaSetting::UBS_BUF_POOL_SPACE_SIZE) + "GB")) << logs;
}

TEST_F(UrmaPoolStartupTest, TC_brpc_func_Init_007)
{
    g_madviseCalls = 0;
    MOCKER(madvise).stubs().will(invoke(MockMadviseFail));
    ASSERT_NO_FATAL_FAILURE(InitPool("1", "1", "1", 8U * SIZE_1M));
    EXPECT_GT(g_madviseCalls, 0U);

    auto *pool = backend_.io_buff_pool_.Get();
    void *miniBlock = pool->allocate(64U * SIZE_1K);
    ASSERT_NE(nullptr, miniBlock);
    void *directBlock = pool->direct_allocate(SIZE_4K);
    ASSERT_NE(nullptr, directBlock);
    pool->deallocate(miniBlock);
    pool->direct_release(directBlock);
}

TEST_F(UrmaPoolStartupTest, TC_brpc_func_Init_008)
{
    auto invalidMini = MakeValidShrinkOptions();
    invalidMini.mini_block_size_kb = 3;
    shrink_allocator::FixedAllocator miniAllocator;
    EXPECT_EQ(UBS_ERROR, miniAllocator.Init(invalidMini));

    auto invalidGeometry = MakeValidShrinkOptions();
    invalidGeometry.block_size_mb = 2;
    invalidGeometry.mini_block_size_kb = 128;
    invalidGeometry.batch_size = 32;
    shrink_allocator::FixedAllocator geometryAllocator;
    EXPECT_EQ(UBS_ERROR, geometryAllocator.Init(invalidGeometry));

    auto invalidThreshold = MakeValidShrinkOptions();
    invalidThreshold.async_expand_threshold = 1.1f;
    shrink_allocator::FixedAllocator thresholdAllocator;
    EXPECT_EQ(UBS_ERROR, thresholdAllocator.Init(invalidThreshold));

    auto invalidTick = MakeValidShrinkOptions();
    invalidTick.shrink_tick_ms = 0;
    shrink_allocator::FixedAllocator tickAllocator;
    EXPECT_EQ(UBS_ERROR, tickAllocator.Init(invalidTick));

    auto validOptions = MakeValidShrinkOptions();
    shrink_allocator::FixedAllocator validAllocator;
    ASSERT_EQ(UBS_OK, validAllocator.Init(validOptions));
    validAllocator.UnInit();
}

TEST_F(UrmaPoolStartupTest, TC_brpc_func_TC_shrink_006)
{
    ASSERT_NO_FATAL_FAILURE(InitPool("0", "256", "64", 16U * SIZE_1M));
    auto *pool = backend_.io_buff_pool_.Get();
    ASSERT_FALSE(pool->shrink_enabled());
    const auto &gc = pool->fixed_allocator_.gc_;
    ASSERT_NE(nullptr, gc.Get());

    void *miniBlock = pool->allocate(64U * SIZE_1K);
    ASSERT_NE(nullptr, miniBlock);
    void *directBlock = pool->direct_allocate(SIZE_4K);
    if (directBlock == nullptr) {
        pool->deallocate(miniBlock);
        FAIL() << "DIRECT allocation failed";
    }

    const size_t miniBlocks = gc->tc_alloc_blocks_.size();
    const size_t directBlocks = gc->direct_alloc_blocks_.size();
    pool->deallocate(miniBlock);
    pool->direct_release(directBlock);

    EXPECT_EQ(miniBlocks, gc->tc_alloc_blocks_.size());
    EXPECT_EQ(directBlocks, gc->direct_alloc_blocks_.size());
}

TEST_F(UrmaPoolStartupTest, TC_brpc_func_Init_009)
{
    const uint32_t TOTAL_POOL_SIZE_MB = UrmaSetting::UBS_BUF_POOL_SPACE_SIZE * SIZE_1K;
    constexpr uint32_t BLOCK_SIZE_MB = 16;
    constexpr uint32_t DIRECT_SIZE_MB = BLOCK_SIZE_MB;
    const uint32_t MINI_SIZE_MB = TOTAL_POOL_SIZE_MB - DIRECT_SIZE_MB;
    const std::string miniSizeMb = std::to_string(MINI_SIZE_MB);
    const std::string directSizeMb = std::to_string(DIRECT_SIZE_MB);

    ASSERT_NO_FATAL_FAILURE(InitPool("0", miniSizeMb.c_str(), directSizeMb.c_str(), BLOCK_SIZE_MB * SIZE_1M));
    const auto &gc = backend_.io_buff_pool_->fixed_allocator_.gc_;
    ASSERT_NE(nullptr, gc.Get());
    EXPECT_EQ(MINI_SIZE_MB / BLOCK_SIZE_MB, gc->tc_alloc_blocks_.size());
    EXPECT_EQ(1U, gc->direct_alloc_blocks_.size());
    EXPECT_EQ(TOTAL_POOL_SIZE_MB / BLOCK_SIZE_MB, registerSegCount_);
}

TEST_F(UrmaPoolStartupTest, TC_brpc_func_Init_010)
{
    ASSERT_NO_FATAL_FAILURE(PreparePool("0", "32753", "16", 16U * SIZE_1M));
    EXPECT_EQ(UBS_ERROR, backend_.InitIoBufPool());
    EXPECT_EQ(nullptr, backend_.io_buff_pool_.Get());
    EXPECT_EQ(0U, registerSegCount_);
}

TEST_F(UrmaPoolStartupTest, StartupFixtureRestoresProcessState)
{
    const auto settings = SaveStartupSettings();
    const auto readEnv = [](const char *name) -> std::optional<std::string> {
        const char *value = std::getenv(name);
        return value == nullptr ? std::nullopt : std::optional<std::string>{value};
    };
    const auto shrinkMode = readEnv("UBS_BUF_SHRINK_ENABLE");
    const auto miniSize = readEnv("UBS_BUF_INIT_SIZE_MB");
    const auto directSize = readEnv("UBS_BUF_DIRECT_INIT_SIZE_MB");
    const auto registerSeg = UrmaApi::urma_register_seg_ptr;
    const auto unregisterSeg = UrmaApi::urma_unregister_seg_ptr;
    const auto deleteContext = UrmaApi::urma_delete_context_ptr;
    const auto allocator = g_zcopy_allocator;

    ASSERT_NO_FATAL_FAILURE(PreparePool("0", "128", "32", 16U * SIZE_1M));
    ASSERT_EQ(BufShrinkMode::DISABLED, UrmaSetting::UBS_BUF_SHRINK_MODE);
    ASSERT_EQ(128U, UrmaSetting::UBS_BUF_INIT_SIZE_MB);
    ASSERT_EQ(32U, UrmaSetting::UBS_BUF_DIRECT_INIT_SIZE_MB);
    ASSERT_NE(registerSeg, UrmaApi::urma_register_seg_ptr);
    RestoreStartupState();
    EXPECT_EQ(settings, SaveStartupSettings());
    EXPECT_EQ(shrinkMode, readEnv("UBS_BUF_SHRINK_ENABLE"));
    EXPECT_EQ(miniSize, readEnv("UBS_BUF_INIT_SIZE_MB"));
    EXPECT_EQ(directSize, readEnv("UBS_BUF_DIRECT_INIT_SIZE_MB"));
    EXPECT_EQ(registerSeg, UrmaApi::urma_register_seg_ptr);
    EXPECT_EQ(unregisterSeg, UrmaApi::urma_unregister_seg_ptr);
    EXPECT_EQ(deleteContext, UrmaApi::urma_delete_context_ptr);
    EXPECT_EQ(allocator, g_zcopy_allocator);
}

TEST_F(UrmaPoolStartupTest, StartupRegistrationFailureRollsBackSegments)
{
    ASSERT_NO_FATAL_FAILURE(PreparePool("1", "16", "8", 8U * SIZE_1M));
    failedRegistration_ = 3;
    const auto allocator = g_zcopy_allocator;
    EXPECT_EQ(UBS_ERROR, backend_.InitIoBufPool());
    EXPECT_EQ(nullptr, backend_.io_buff_pool_.Get());
    EXPECT_EQ(allocator, g_zcopy_allocator);
    EXPECT_EQ(3U, registerAttempts_);
    ASSERT_EQ(2U, registerSegCount_);
    ExpectAllSegmentsUnregistered();
    backend_.UnInitIoBufPool();
    ExpectAllSegmentsUnregistered();
}

TEST_F(UrmaPoolStartupTest, RetireAndUninitUnregisterEachSegmentOnce)
{
    ASSERT_NO_FATAL_FAILURE(InitPool("1", "8", "8", 8U * SIZE_1M));
    auto &gc = *backend_.io_buff_pool_->shrink_allocator_->gc_.Get();
    gc.maintainer_.Stop(gc);
    ASSERT_EQ(UBS_OK, gc.maintainer_.DoExpandDirect(gc));
    ASSERT_EQ(3U, registeredSegments_.size());
    auto &segment = registeredSegments_.back();
    auto &target = gc.blocks_[gc.BlockIndexOf(segment.mva)];
    ASSERT_EQ(shrink::BlockState::FULL_FREE, target.state);
    gc.maintainer_.TryRetire(gc, target.fullFreeSinceMs + gc.options_.shrink_decay_ms);
    EXPECT_EQ(shrink::BlockState::RETIRED, target.state);
    ASSERT_EQ(1U, unregisterCalls_.size());
    EXPECT_EQ(&segment, unregisterCalls_.front());

    backend_.UnInitIoBufPool();
    EXPECT_EQ(nullptr, backend_.io_buff_pool_.Get());
    ExpectAllSegmentsUnregistered();
    backend_.UnInitIoBufPool();
    ExpectAllSegmentsUnregistered();
}

class MemoryShrinkTcTest : public testing::Test {
protected:
    void TearDown() override
    {
        ReleaseAdd();
        allocator_.UnInit();
        GlobalMockObject::verify();
    }

    void InitPool(uint16_t miniBlocks = 2, uint16_t directBlocks = 1, bool asyncExpand = false,
                  uint32_t miniFloor = 0, uint32_t directFloor = 0, uint32_t decayMs = 60000,
                  uint32_t tickMs = 1000, uint32_t cooldownMs = 200, uint32_t freeRatio = 80)
    {
        shrink::FixedAllocatorOptions options{};
        options.pool_space_size_gb = 2;
        options.block_size_mb = 2;
        options.init_size_mb = static_cast<uint32_t>(miniBlocks) * options.block_size_mb;
        options.init_direct_size_mb = static_cast<uint32_t>(directBlocks) * options.block_size_mb;
        options.mini_block_size_kb = 64;
        options.batch_size = 16;
        options.async_expand = asyncExpand;
        options.async_expand_threshold = 0.8f;
        options.shrink_min_resident_mini_blocks = miniFloor;
        options.shrink_min_resident_direct_blocks = directFloor;
        options.shrink_decay_ms = decayMs;
        options.shrink_tick_ms = tickMs;
        options.shrink_cooldown_ms = cooldownMs;
        options.shrink_free_ratio = freeRatio;
        options.expanded_callback = [this](uintptr_t address, uint64_t, uint32_t flags) {
            std::unique_lock<std::mutex> lock(callbackMutex_);
            if (flags == shrink::ADD) {
                if (pauseAdd_) {
                    addPaused_ = true;
                    callbackCv_.notify_all();
                    const auto released = [this] { return !pauseAdd_; };
                    if (manualAddRelease_) {
                        callbackCv_.wait(lock, released);
                    } else if (!callbackCv_.wait_for(lock, std::chrono::milliseconds(100), released)) {
                        return UBS_ERROR;
                    }
                }
                if (failAdd_.load()) {
                    return UBS_ERROR;
                }
                addAddresses_.push_back(address);
            } else {
                ++removeCount_;
            }
            return UBS_OK;
        };
        ASSERT_EQ(UBS_OK, allocator_.Init(options));
    }

    shrink::FixedPoolDumpData Snapshot()
    {
        shrink::FixedPoolDumpData snapshot;
        EXPECT_TRUE(allocator_.DfxCollectDumpData(snapshot));
        return snapshot;
    }

    uint64_t AvailableMinis()
    {
        shrink::FixedPoolDumpData snapshot;
        if (!allocator_.DfxCollectDumpData(snapshot)) {
            return 0;
        }
        uint64_t available = snapshot.miniFreeMinis;
        for (const auto &tc : snapshot.tcs) {
            available += tc.unaligned + tc.alignedMinis;
        }
        return available;
    }

    std::vector<uintptr_t> AllocateMinis(uint32_t count)
    {
        std::vector<uintptr_t> addresses;
        addresses.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            uintptr_t address = 0;
            if (!allocator_.Allocate(address)) {
                break;
            }
            addresses.push_back(address);
        }
        return addresses;
    }

    void FreeMinis(const std::vector<uintptr_t> &addresses)
    {
        for (uintptr_t address : addresses) {
            allocator_.Free(address);
        }
    }

    void ExerciseMiniRelease(uint32_t count, shrink::FixedPoolDumpData &held, shrink::FixedPoolDumpData &released)
    {
        const auto addresses = AllocateMinis(count);
        ASSERT_EQ(count, addresses.size());
        held = Snapshot();
        FreeMinis(addresses);
        released = Snapshot();
    }

    template <typename Predicate>
    bool WaitFor(Predicate predicate, uint32_t timeoutMs = 100)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            if (predicate()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return predicate();
    }

    std::vector<uintptr_t> AddAddresses() const
    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        return addAddresses_;
    }

    uint32_t RemoveCount() const
    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        return removeCount_;
    }

    shrink::FixedGlobalCache &Gc()
    {
        return *allocator_.gc_.Get();
    }

    shrink::BlockMeta &Block(uintptr_t address)
    {
        return Gc().blocks_[Gc().BlockIndexOf(address)];
    }

    void RetireAt(uint64_t nowMs)
    {
        Gc().maintainer_.TryRetire(Gc(), nowMs);
    }

    shrink::BlockMeta *DirectCandidate()
    {
        auto *candidate = Gc().shrink_.candidateHead;
        while (candidate != nullptr && !candidate->isDirect) {
            candidate = candidate->candNext;
        }
        return candidate;
    }

    void PauseAdd(bool manualRelease = false)
    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        addPaused_ = false;
        manualAddRelease_ = manualRelease;
        pauseAdd_ = true;
    }

    void ReleaseAdd()
    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        pauseAdd_ = false;
        callbackCv_.notify_all();
    }

    bool AddPaused() const
    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        return addPaused_ && pauseAdd_;
    }

    bool MiniExpanded(uint32_t resident, uint64_t rounds)
    {
        const auto state = Snapshot();
        auto &maintainer = Gc().maintainer_;
        std::lock_guard<std::mutex> lock(maintainer.mutex);
        return state.miniResident == resident && state.expandMiniTotal == rounds && !maintainer.miniExpandPending;
    }

    void PrepareRetiredExpansion(uintptr_t &expanded)
    {
        ASSERT_NO_FATAL_FAILURE(InitPool(1));
        std::thread worker([this] {
            const auto addresses = AllocateMinis(48);
            EXPECT_EQ(48U, addresses.size());
            FreeMinis(addresses);
        });
        worker.join();
        Gc().maintainer_.Stop(Gc());
        const auto adds = AddAddresses();
        ASSERT_EQ(3U, adds.size());
        expanded = adds.back();
        auto &target = Block(expanded);
        ASSERT_EQ(shrink::BlockState::FULL_FREE, target.state);
        ASSERT_EQ(64U, Snapshot().miniFreeMinis);
        Gc().shrink_.Remove(target);
        Gc().shrink_.Push(target);
        RetireAt(shrink::FixedGlobalCache::NowMs() + DECAY_MS);
        ASSERT_EQ(shrink::BlockState::RETIRED, target.state);
        ASSERT_EQ(1U, Snapshot().miniResident);
    }

    void CheckSharedCooldown(bool firstDirect)
    {
        ASSERT_NO_FATAL_FAILURE(InitPool(2, 2, false, firstDirect ? 2 : 1, 1));
        Gc().maintainer_.Stop(Gc());
        const uint32_t miniFloor = firstDirect ? 2 : 1;
        if (firstDirect) {
            const auto highWater = Snapshot().highWater;
            ASSERT_EQ(UBS_OK, Gc().maintainer_.ExpandMiniFromHighWater(Gc()));
            ASSERT_EQ(3U, Snapshot().miniResident);
            EXPECT_EQ(highWater, AddAddresses().back());
            auto *direct = DirectCandidate();
            ASSERT_NE(nullptr, direct);
            Gc().shrink_.Remove(*direct);
            Gc().shrink_.Push(*direct);
        }
        const auto now = shrink::FixedGlobalCache::NowMs() + DECAY_MS;
        RetireAt(now);
        EXPECT_EQ(firstDirect ? 1U : 2U, Snapshot().dirResident);
        EXPECT_EQ(firstDirect ? 3U : 1U, Snapshot().miniResident);
        RetireAt(now + 199);
        EXPECT_EQ(1U, RemoveCount());
        RetireAt(now + 200);
        EXPECT_EQ(2U, RemoveCount());
        EXPECT_EQ(1U, Snapshot().dirResident);
        EXPECT_EQ(miniFloor, Snapshot().miniResident);
    }

    static constexpr uint32_t BLOCK_BYTES = 2U * SIZE_1M;
    static constexpr uint32_t LINK_BYTES = 256U * SIZE_1K;
    static constexpr uint32_t DECAY_MS = 60000;

    shrink::FixedAllocator allocator_;
    std::condition_variable callbackCv_;
    bool pauseAdd_{false};
    bool addPaused_{false};
    bool manualAddRelease_{false};
    mutable std::mutex callbackMutex_;
    std::vector<uintptr_t> addAddresses_;
    uint32_t removeCount_{0};
    std::atomic<bool> failAdd_{false};
};

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_alloc_001)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 1, true));
    uintptr_t links[6]{};
    for (size_t i = 0; i < 6; ++i) {
        ASSERT_TRUE(allocator_.DirectAllocate(LINK_BYTES, links[i]));
        const auto snapshot = Snapshot();
        EXPECT_EQ((i + 1) * LINK_BYTES, snapshot.dirAllocatedBytes);
        EXPECT_EQ(1U, snapshot.dirResident);
    }
    EXPECT_FALSE(Gc().maintainer_.NeedDirectAsyncExpand(Gc()));
    EXPECT_EQ(0U, Snapshot().expandDirectTotal);
    for (auto address : links) {
        allocator_.DirectFree(address);
    }
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_alloc_002)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 1, true));
    uintptr_t below = 0;
    uintptr_t crossing = 0;
    ASSERT_TRUE(allocator_.DirectAllocate(6 * LINK_BYTES, below));
    EXPECT_FALSE(Gc().maintainer_.NeedDirectAsyncExpand(Gc()));
    ASSERT_TRUE(allocator_.DirectAllocate(LINK_BYTES, crossing));
    ASSERT_TRUE(WaitFor([this] { return Snapshot().expandDirectTotal == 1; }, 100));
    const auto after = Snapshot();
    EXPECT_EQ(2U, after.dirResident);
    EXPECT_EQ(7U * LINK_BYTES, after.dirAllocatedBytes);
    EXPECT_EQ(0U, after.expandDirectFail);
    allocator_.DirectFree(below);
    allocator_.DirectFree(crossing);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_alloc_003)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    uintptr_t chunks[4]{};
    for (auto &address : chunks) {
        ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES / 4, address));
    }
    allocator_.DirectFree(chunks[0]);
    allocator_.DirectFree(chunks[2]);
    EXPECT_FALSE(Gc().maintainer_.NeedDirectAsyncExpand(Gc()));
    uintptr_t large = 0;
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES / 2, large));
    EXPECT_EQ(2U, Snapshot().dirResident);
    EXPECT_NE(Block(chunks[1]).blockIndex, Block(large).blockIndex);
    Gc().maintainer_.Stop(Gc());
    Gc().space_.end_ = Gc().space_.HighWaterRef();
    uintptr_t unavailable = 0;
    EXPECT_FALSE(allocator_.DirectAllocate(BLOCK_BYTES, unavailable));
    allocator_.DirectFree(chunks[1]);
    allocator_.DirectFree(chunks[3]);
    allocator_.DirectFree(large);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_alloc_004)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    uintptr_t blocks[4]{};
    for (size_t i = 0; i < 4; ++i) {
        ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES, blocks[i]));
        const auto snapshot = Snapshot();
        EXPECT_EQ(i + 1, snapshot.dirResident);
        EXPECT_EQ(i, snapshot.expandDirectTotal);
    }
    for (auto address : blocks) {
        allocator_.DirectFree(address);
    }
    EXPECT_EQ(0U, Snapshot().dirAllocatedBytes);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_alloc_005)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    const auto before = Snapshot();
    uintptr_t send = 0;
    uintptr_t recv = 0;
    ASSERT_TRUE(allocator_.DirectAllocate(LINK_BYTES / 2, send));
    ASSERT_TRUE(allocator_.DirectAllocate(LINK_BYTES / 2, recv));
    EXPECT_EQ(before.dirAllocatedBytes + LINK_BYTES, Snapshot().dirAllocatedBytes);
    EXPECT_EQ(before.dirLiveChunks + 2, Snapshot().dirLiveChunks);
    uintptr_t unaligned = 0;
    ASSERT_TRUE(allocator_.DirectAllocate(SIZE_4K + 1, unaligned));
    EXPECT_EQ(before.dirAllocatedBytes + LINK_BYTES + 2 * SIZE_4K, Snapshot().dirAllocatedBytes);
    allocator_.DirectFree(unaligned);
    allocator_.DirectFree(send);
    allocator_.DirectFree(recv);
    EXPECT_EQ(before.dirAllocatedBytes, Snapshot().dirAllocatedBytes);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_alloc_006)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 1, true));
    Gc().maintainer_.Stop(Gc());
    uintptr_t held = 0;
    {
        std::lock_guard<std::mutex> lock(Gc().mutex_);
        ASSERT_TRUE(Gc().DirectAllocateLocked(BLOCK_BYTES, held));
    }
    MOCKER_CPP(&shrink::Maintainer::RequestExpandDirect)
        .expects(exactly(64))
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    uintptr_t unavailable = 0;
    EXPECT_FALSE(allocator_.DirectAllocate(SIZE_4K, unavailable));
    GlobalMockObject::verify();
    EXPECT_EQ(1U, Snapshot().dirResident);
    allocator_.DirectFree(held);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_free_001)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    uintptr_t links[3][2]{};
    for (auto &link : links) {
        for (auto &address : link) {
            ASSERT_TRUE(allocator_.DirectAllocate(LINK_BYTES / 2, address));
        }
    }
    for (size_t i = 0; i < 3; ++i) {
        allocator_.DirectFree(links[i][0]);
        allocator_.DirectFree(links[i][1]);
        EXPECT_EQ((2 - i) * LINK_BYTES, Snapshot().dirAllocatedBytes);
    }
    EXPECT_EQ(0U, Snapshot().dirLiveChunks);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_free_002)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    uintptr_t links[4][2]{};
    for (auto &link : links) {
        for (auto &address : link) {
            ASSERT_TRUE(allocator_.DirectAllocate(LINK_BYTES / 2, address));
        }
    }
    uint32_t remaining = 4;
    for (auto index : {2, 0, 3, 1}) {
        allocator_.DirectFree(links[index][1]);
        allocator_.DirectFree(links[index][0]);
        EXPECT_EQ(--remaining * LINK_BYTES, Snapshot().dirAllocatedBytes);
    }
    EXPECT_EQ(0U, Snapshot().dirLiveChunks);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_free_003)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    uintptr_t first = 0;
    uintptr_t second = 0;
    uintptr_t tail = 0;
    ASSERT_TRUE(allocator_.DirectAllocate(LINK_BYTES, first));
    ASSERT_TRUE(allocator_.DirectAllocate(LINK_BYTES, second));
    ASSERT_EQ(first + LINK_BYTES, second);
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES - 2 * LINK_BYTES, tail));
    allocator_.DirectFree(second);
    allocator_.DirectFree(first);
    uintptr_t merged = 0;
    ASSERT_TRUE(allocator_.DirectAllocate(2 * LINK_BYTES, merged));
    EXPECT_EQ(first, merged);
    EXPECT_EQ(1U, Snapshot().dirResident);
    allocator_.DirectFree(merged);
    allocator_.DirectFree(tail);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_shrink_001)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 2));
    Gc().maintainer_.Stop(Gc());
    uintptr_t address = 0;
    ASSERT_TRUE(allocator_.DirectAllocate(LINK_BYTES, address));
    allocator_.DirectFree(address);
    const auto ready = Block(address).fullFreeSinceMs + DECAY_MS;
    RetireAt(ready);
    EXPECT_EQ(2U, Snapshot().dirResident);
    EXPECT_EQ(0U, Snapshot().shrinkDirectTotal);

    allocator_.UnInit();
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 2, false, 0, 1));
    Gc().maintainer_.Stop(Gc());
    ASSERT_TRUE(allocator_.DirectAllocate(LINK_BYTES, address));
    allocator_.DirectFree(address);
    const auto highWater = Snapshot().highWater;
    RetireAt(Block(address).fullFreeSinceMs + DECAY_MS);
    EXPECT_EQ(shrink::BlockState::RETIRED, Block(address).state);
    EXPECT_EQ(1U, Snapshot().dirResident);
    EXPECT_EQ(highWater, Snapshot().highWater);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_shrink_002)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    uintptr_t initial = 0;
    uintptr_t expanded = 0;
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES, initial));
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES, expanded));
    Gc().maintainer_.Stop(Gc());
    allocator_.DirectFree(initial);
    allocator_.DirectFree(expanded);
    RetireAt(Block(expanded).fullFreeSinceMs + DECAY_MS);
    EXPECT_EQ(shrink::BlockState::RETIRED, Block(expanded).state);
    EXPECT_EQ(shrink::BlockState::FULL_FREE, Block(initial).state);
    EXPECT_EQ(1U, Snapshot().dirResident);
    EXPECT_EQ(1U, Snapshot().dirFreeVa);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_shrink_003)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 6, false, 0, 1));
    Gc().maintainer_.Stop(Gc());
    uintptr_t first = 0;
    uintptr_t second = 0;
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES, first));
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES, second));
    const auto before = Snapshot();
    RetireAt(shrink::FixedGlobalCache::NowMs() + DECAY_MS);
    EXPECT_EQ(6U, Snapshot().dirResident);
    allocator_.DirectFree(second);
    RetireAt(Block(second).fullFreeSinceMs + DECAY_MS);
    EXPECT_EQ(5U, Snapshot().dirResident);
    EXPECT_EQ(4U, Gc().shrink_.claim.waterline);
    EXPECT_EQ(4U, Gc().shrink_.claim.free - 1);
    EXPECT_EQ(before.miniResident, Snapshot().miniResident);
    allocator_.DirectFree(first);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_shrink_004)
{
    ASSERT_NO_FATAL_FAILURE(CheckSharedCooldown(true));
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Direct_shrink_005)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 2, false, 0, 1));
    Gc().maintainer_.Stop(Gc());
    uintptr_t address = 0;
    uintptr_t other = 0;
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES, address));
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES, other));
    allocator_.DirectFree(address);
    auto &target = Block(address);
    target.fullFreeSinceMs -= 1;
    const auto oldStart = target.fullFreeSinceMs;
    RetireAt(oldStart + DECAY_MS - 1);
    EXPECT_EQ(shrink::BlockState::FULL_FREE, target.state);

    uintptr_t reused = 0;
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES, reused));
    ASSERT_EQ(address, reused);
    EXPECT_EQ(shrink::BlockState::ACTIVE, target.state);
    EXPECT_EQ(nullptr, DirectCandidate());
    allocator_.DirectFree(reused);
    ASSERT_GT(target.fullFreeSinceMs, oldStart);
    allocator_.DirectFree(other);
    Block(other).fullFreeSinceMs = target.fullFreeSinceMs + 1;
    RetireAt(target.fullFreeSinceMs + DECAY_MS - 1);
    EXPECT_EQ(shrink::BlockState::FULL_FREE, target.state);
    RetireAt(target.fullFreeSinceMs + DECAY_MS);
    EXPECT_EQ(shrink::BlockState::RETIRED, target.state);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Pool_001)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    const auto before = Snapshot();
    pthread_spin_lock(&Gc().spinlock_aligned_);
    Gc().space_.end_ = before.highWater + 2 * BLOCK_BYTES;
    pthread_spin_unlock(&Gc().spinlock_aligned_);
    ASSERT_EQ(UBS_OK, Gc().maintainer_.ExpandMiniFromHighWater(Gc()));
    ASSERT_EQ(UBS_OK, Gc().maintainer_.ExpandDirectFromHighWater(Gc()));
    const auto after = Snapshot();
    EXPECT_EQ(before.miniResident + 1, after.miniResident);
    EXPECT_EQ(before.dirResident + 1, after.dirResident);
    EXPECT_EQ(before.highWater + 2 * BLOCK_BYTES, after.highWater);
    const auto adds = AddAddresses();
    ASSERT_EQ(before.blocksCut + 2, adds.size());
    EXPECT_EQ(before.highWater, adds[before.blocksCut]);
    EXPECT_EQ(before.highWater + BLOCK_BYTES, adds.back());
    EXPECT_EQ(0U, Snapshot().expandRoom);
    EXPECT_EQ(UBS_ERROR, Gc().maintainer_.ExpandMiniFromHighWater(Gc()));
    EXPECT_EQ(UBS_ERROR, Gc().maintainer_.ExpandDirectFromHighWater(Gc()));
    const auto held = AllocateMinis(static_cast<uint32_t>(after.miniTotalMinis));
    ASSERT_EQ(after.miniTotalMinis, held.size());
    ASSERT_EQ(0U, Snapshot().miniFreeMinis);
    uintptr_t first = 0;
    uintptr_t second = 0;
    uintptr_t unavailable = 0;
    ASSERT_TRUE(Gc().maintainer_.running.load());
    EXPECT_FALSE(allocator_.Allocate(unavailable));
    EXPECT_EQ(1U, Snapshot().expandMiniFail);
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES, first));
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES, second));
    EXPECT_FALSE(allocator_.DirectAllocate(SIZE_4K, unavailable));
    EXPECT_EQ(adds, AddAddresses());
    EXPECT_EQ(after.highWater, Snapshot().highWater);
    allocator_.DirectFree(second);
    allocator_.DirectFree(first);
    FreeMinis(held);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Pool_002)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 2, false, 1, 1));
    Gc().maintainer_.Stop(Gc());
    const auto ready = shrink::FixedGlobalCache::NowMs() + DECAY_MS;
    RetireAt(ready);
    RetireAt(ready + 200);
    const auto retired = Snapshot();
    ASSERT_EQ(1U, retired.miniFreeVa);
    ASSERT_EQ(1U, retired.dirFreeVa);
    const auto mini = Gc().blocks_[Gc().mini_.retiredVas.back()].address;
    const auto direct = Gc().blocks_[Gc().direct_.retiredVas.back()].address;
    ASSERT_NE(mini, direct);

    const auto held = AllocateMinis(32);
    ASSERT_EQ(32U, held.size());
    ASSERT_TRUE(Gc().maintainer_.NeedAsyncExpand(Gc()));
    const auto addsBeforeReuse = AddAddresses().size();
    ASSERT_EQ(UBS_OK, Gc().maintainer_.DoExpandMini(Gc()));
    const auto addsAfterReuse = AddAddresses();
    ASSERT_EQ(addsBeforeReuse + 1, addsAfterReuse.size());
    EXPECT_EQ(mini, addsAfterReuse[addsBeforeReuse]);
    EXPECT_EQ(retired.miniResident + 1, Snapshot().miniResident);
    EXPECT_EQ(retired.highWater, Snapshot().highWater);
    ASSERT_EQ(0U, Snapshot().miniFreeVa);
    ASSERT_EQ(1U, Snapshot().dirFreeVa);

    const auto extra = AllocateMinis(32);
    ASSERT_EQ(32U, extra.size());
    ASSERT_TRUE(Gc().maintainer_.NeedAsyncExpand(Gc()));
    ASSERT_EQ(UBS_OK, Gc().maintainer_.DoExpandMini(Gc()));
    EXPECT_EQ(retired.highWater, AddAddresses().back());
    EXPECT_EQ(retired.miniResident + 2, Snapshot().miniResident);
    EXPECT_EQ(1U, Snapshot().dirFreeVa);
    uintptr_t directHeld = 0;
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES, directHeld));
    ASSERT_TRUE(Gc().maintainer_.NeedDirectAsyncExpand(Gc()));
    ASSERT_EQ(UBS_OK, Gc().maintainer_.DoExpandDirect(Gc()));
    EXPECT_EQ(direct, AddAddresses().back());
    EXPECT_EQ(retired.dirResident + 1, Snapshot().dirResident);
    EXPECT_EQ(retired.highWater + BLOCK_BYTES, Snapshot().highWater);
    allocator_.DirectFree(directHeld);
    FreeMinis(extra);
    FreeMinis(held);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Pool_003)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 3, false, 0, 1));
    Gc().maintainer_.Stop(Gc());
    const auto *candidate = DirectCandidate();
    ASSERT_NE(nullptr, candidate);
    const auto target = candidate->address;
    const auto callback = Gc().options_.expanded_callback;
    Gc().options_.expanded_callback = [callback, target](uintptr_t address, uint64_t size, uint32_t flags) {
        return address == target && flags == shrink::REMOVE ? UBS_ERROR : callback(address, size, flags);
    };
    const auto ready = shrink::FixedGlobalCache::NowMs() + DECAY_MS;
    RetireAt(ready);
    EXPECT_EQ(shrink::BlockState::ERROR, Block(target).state);
    EXPECT_EQ(0U, Snapshot().dirFreeVa);
    EXPECT_EQ(1U, Snapshot().shrinkDirectFail);
    RetireAt(ready + 200);
    EXPECT_EQ(1U, Snapshot().shrinkDirectTotal);
    for (uint32_t i = 0; i < 2; ++i) {
        ASSERT_EQ(UBS_OK, Gc().maintainer_.DoExpandDirect(Gc()));
        EXPECT_NE(target, AddAddresses().back());
    }
    EXPECT_EQ(shrink::BlockState::ERROR, Block(target).state);
    Gc().options_.expanded_callback = callback;
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Pool_004)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 2, false, 0, 1));
    Gc().maintainer_.Stop(Gc());
    auto *target = DirectCandidate();
    ASSERT_NE(nullptr, target);
    MOCKER(madvise).expects(once()).will(returnValue(-1));
    RetireAt(shrink::FixedGlobalCache::NowMs() + DECAY_MS);
    GlobalMockObject::verify();
    EXPECT_EQ(shrink::BlockState::RETIRED, target->state);
    ASSERT_EQ(UBS_OK, Gc().maintainer_.DoExpandDirect(Gc()));
    EXPECT_EQ(target->address, AddAddresses().back());
    uintptr_t initial = 0;
    uintptr_t reused = 0;
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES, initial));
    ASSERT_TRUE(allocator_.DirectAllocate(BLOCK_BYTES, reused));
    EXPECT_TRUE(initial == target->address || reused == target->address);
    allocator_.DirectFree(initial);
    allocator_.DirectFree(reused);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Pool_005)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 2, false, 1, 1));
    Gc().maintainer_.Stop(Gc());
    const auto callback = Gc().options_.expanded_callback;
    Gc().options_.expanded_callback = [this, callback](uintptr_t address, uint64_t size, uint32_t flags) {
        if (flags == shrink::REMOVE) {
            const auto &meta = Block(address);
            EXPECT_EQ(shrink::BlockState::RETIRING, meta.state);
            if (meta.isDirect) {
                EXPECT_FALSE(shrink::DirectPool::IsUsable(meta));
                uintptr_t available = 0;
                if (allocator_.DirectAllocate(BLOCK_BYTES, available)) {
                    EXPECT_NE(address, available);
                    allocator_.DirectFree(available);
                } else {
                    ADD_FAILURE() << "Expected a surviving DIRECT block";
                }
            } else {
                EXPECT_EQ(nullptr, meta.freeHead);
                EXPECT_EQ(0U, meta.freeMinis);
            }
        }
        return callback(address, size, flags);
    };
    const auto ready = shrink::FixedGlobalCache::NowMs() + DECAY_MS;
    RetireAt(ready);
    RetireAt(ready + 200);
    Gc().options_.expanded_callback = callback;
    EXPECT_EQ(1U, Snapshot().shrinkMiniTotal);
    EXPECT_EQ(1U, Snapshot().shrinkDirectTotal);
    EXPECT_EQ(1U, Snapshot().miniFreeVa);
    EXPECT_EQ(1U, Snapshot().dirFreeVa);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_Pool_006)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 2, false, 0, 1));
    RetireAt(shrink::FixedGlobalCache::NowMs() + DECAY_MS);
    ASSERT_EQ(1U, Snapshot().dirFreeVa);
    const auto before = Snapshot();
    const auto removes = RemoveCount();
    const auto callback = Gc().options_.expanded_callback;
    Gc().options_.expanded_callback = [this, callback](uintptr_t address, uint64_t size, uint32_t flags) {
        if (flags == shrink::REMOVE) {
            EXPECT_FALSE(Gc().maintainer_.thread.joinable());
            unsigned char residency = 0;
            EXPECT_EQ(0, mincore(reinterpret_cast<void *>(address), SIZE_4K, &residency));
        }
        return callback(address, size, flags);
    };
    allocator_.UnInit();
    EXPECT_EQ(removes + before.miniResident + before.dirResident, RemoveCount());
    unsigned char residency = 0;
    const int result = mincore(reinterpret_cast<void *>(before.vaStart), SIZE_4K, &residency);
    const int savedErrno = errno;
    EXPECT_EQ(-1, result);
    EXPECT_EQ(ENOMEM, savedErrno);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_alloc_001)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    const auto before = Snapshot();
    ASSERT_EQ(64U, before.miniTotalMinis);
    const uint64_t availableBefore = AvailableMinis();

    uintptr_t address = 0;
    ASSERT_TRUE(allocator_.Allocate(address));
    EXPECT_NE(0U, address);
    EXPECT_EQ(address, allocator_.MiniBlockHead(address));
    EXPECT_EQ(availableBefore - 1, AvailableMinis());

    allocator_.Free(address);
    EXPECT_EQ(availableBefore, AvailableMinis());
    EXPECT_EQ(before.miniResident, Snapshot().miniResident);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_alloc_003)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    uintptr_t seed = 0;
    ASSERT_TRUE(allocator_.Allocate(seed));
    auto &tc = allocator_.GetTC();
    ASSERT_EQ(15U, tc.unaligned_free_count_);
    const auto before = Snapshot();
    const auto expected = reinterpret_cast<uintptr_t>(tc.unaligned_head_);
    uintptr_t address = 0;
    ASSERT_TRUE(allocator_.Allocate(address));
    EXPECT_EQ(expected, address);
    EXPECT_EQ(14U, tc.unaligned_free_count_);
    EXPECT_EQ(before.miniFreeMinis, Snapshot().miniFreeMinis);
    EXPECT_EQ(before.expandMiniTotal, Snapshot().expandMiniTotal);
    allocator_.Free(address);
    allocator_.Free(seed);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_alloc_004)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    const auto seed = AllocateMinis(1);
    ASSERT_EQ(1U, seed.size());
    auto &tc = allocator_.GetTC();
    ASSERT_EQ(15U, tc.unaligned_free_count_);
    const auto before = Snapshot();
    const auto addresses = AllocateMinis(8);
    ASSERT_EQ(8U, addresses.size());
    EXPECT_EQ(8U, std::set<uintptr_t>(addresses.begin(), addresses.end()).size());
    EXPECT_EQ(7U, tc.unaligned_free_count_);
    EXPECT_EQ(before.miniFreeMinis, Snapshot().miniFreeMinis);
    EXPECT_EQ(before.miniResident, Snapshot().miniResident);
    FreeMinis(addresses);
    FreeMinis(seed);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_alloc_005)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    constexpr uint32_t THREADS = 4;
    constexpr uint32_t PER_THREAD = 16;
    std::vector<uintptr_t> held[THREADS];
    std::mutex mutex;
    std::condition_variable cv;
    uint32_t ready = 0;
    bool release = false;
    std::vector<std::thread> threads;
    for (uint32_t i = 0; i < THREADS; ++i) {
        threads.emplace_back([&, i] {
            held[i] = AllocateMinis(PER_THREAD);
            {
                std::unique_lock<std::mutex> lock(mutex);
                ++ready;
                cv.notify_all();
                cv.wait(lock, [&] { return release; });
            }
            FreeMinis(held[i]);
        });
    }
    {
        std::unique_lock<std::mutex> lock(mutex);
        const bool allReady = cv.wait_for(lock, std::chrono::milliseconds(100), [&] { return ready == THREADS; });
        EXPECT_TRUE(allReady);
        if (allReady) {
            std::set<uintptr_t> unique;
            for (const auto &addresses : held) {
                EXPECT_EQ(PER_THREAD, addresses.size());
                unique.insert(addresses.begin(), addresses.end());
            }
            EXPECT_EQ(THREADS * PER_THREAD, unique.size());
            EXPECT_EQ(0U, Snapshot().miniFreeMinis);
        }
        release = true;
    }
    cv.notify_all();
    for (auto &thread : threads) {
        thread.join();
    }
    EXPECT_EQ(64U, Snapshot().miniFreeMinis);
    EXPECT_EQ(2U, Snapshot().miniResident);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_alloc_006)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    const auto seed = AllocateMinis(1);
    ASSERT_EQ(1U, seed.size());
    auto &tc = allocator_.GetTC();
    ASSERT_EQ(15U, tc.unaligned_free_count_);
    const auto before = Snapshot();
    constexpr uint16_t COUNT = 8;
    uintptr_t addresses[COUNT]{};
    auto *output = addresses;
    ASSERT_TRUE(allocator_.BatchAllocate(COUNT, output));
    EXPECT_EQ(7U, tc.unaligned_free_count_);
    EXPECT_EQ(0U, tc.n_m_aligned_free_count_);
    for (uint16_t i = 1; i < COUNT; ++i) {
        EXPECT_EQ(64U * SIZE_1K, addresses[i] - addresses[i - 1]);
    }
    EXPECT_EQ(before.miniFreeMinis, Snapshot().miniFreeMinis);
    EXPECT_EQ(before.miniResident, Snapshot().miniResident);
    allocator_.BatchFree(COUNT, addresses);
    FreeMinis(seed);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_alloc_007)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    const auto seed = AllocateMinis(16);
    ASSERT_EQ(16U, seed.size());
    FreeMinis(seed);
    auto &tc = allocator_.GetTC();
    ASSERT_EQ(16U, tc.n_m_aligned_free_count_);
    const auto before = Snapshot();
    shrink::FixedLinkedBlock *head = nullptr;
    ASSERT_TRUE(allocator_.BatchAllocateWithLinkList(16, head));
    EXPECT_EQ(0U, tc.n_m_aligned_free_count_);
    EXPECT_EQ(0U, tc.unaligned_free_count_);
    EXPECT_EQ(before.miniFreeMinis, Snapshot().miniFreeMinis);
    EXPECT_EQ(before.miniResident, Snapshot().miniResident);
    uintptr_t addresses[16]{};
    for (auto &address : addresses) {
        ASSERT_NE(nullptr, head);
        address = reinterpret_cast<uintptr_t>(head);
        head = head->next;
    }
    EXPECT_EQ(nullptr, head);
    allocator_.BatchFree(15, addresses);
    EXPECT_EQ(15U, tc.unaligned_free_count_);
    allocator_.Free(addresses[15]);
    EXPECT_EQ(0U, tc.unaligned_free_count_);
    EXPECT_EQ(16U, tc.n_m_aligned_free_count_);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_alloc_008)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 1, true));
    MOCKER_CPP(&shrink::Maintainer::RequestExpandMini)
        .expects(never())
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    const auto addresses = AllocateMinis(48);
    GlobalMockObject::verify();
    ASSERT_EQ(48U, addresses.size());
    EXPECT_TRUE(MiniExpanded(2, 0));
    FreeMinis(addresses);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_alloc_009)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 1, true));
    const auto before = Snapshot();
    const auto addresses = AllocateMinis(52);
    ASSERT_EQ(52U, addresses.size());
    ASSERT_TRUE(WaitFor([this] { return MiniExpanded(3, 1); }));
    EXPECT_EQ(before.highWater, AddAddresses().back());
    EXPECT_EQ(before.miniTotalMinis + 32, Snapshot().miniTotalMinis);
    FreeMinis(addresses);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_alloc_010)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 1, true));
    PauseAdd();
    auto addresses = AllocateMinis(52);
    const bool paused = WaitFor([this] { return AddPaused(); });
    EXPECT_EQ(52U, addresses.size());
    EXPECT_TRUE(paused);
    EXPECT_EQ(0U, Snapshot().expandMiniTotal);
    ReleaseAdd();
    ASSERT_TRUE(WaitFor([this] { return MiniExpanded(3, 1); }));

    const auto secondHighWater = Snapshot().highWater;
    const auto extra = AllocateMinis(28);
    addresses.insert(addresses.end(), extra.begin(), extra.end());
    ASSERT_EQ(80U, addresses.size());
    ASSERT_TRUE(WaitFor([this] { return MiniExpanded(4, 2); }));
    EXPECT_EQ(secondHighWater, AddAddresses().back());
    FreeMinis(addresses);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_alloc_012)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(1));
    shrink::FixedMiniBlock *held = nullptr;
    ASSERT_EQ(32U, Gc().BatchAllocate(32, shrink::BatchFill::AllowPartial, held));
    ASSERT_TRUE(Gc().maintainer_.NeedAsyncExpand(Gc()));
    PauseAdd(true);
    ASSERT_EQ(UBS_OK, Gc().maintainer_.RequestExpandDirect(Gc(), shrink::ExpandWait::Async));
    ASSERT_TRUE(WaitFor([this] { return AddPaused(); }));

    bool allocated = false;
    std::atomic<bool> finished{false};
    std::thread requester([this, &allocated, &finished] {
        uintptr_t address = 0;
        allocated = allocator_.Allocate(address);
        if (allocated) {
            allocator_.Free(address);
        }
        finished.store(true);
    });
    auto &maintainer = Gc().maintainer_;
    const bool syncPending = WaitFor([&] {
        std::lock_guard<std::mutex> lock(maintainer.mutex);
        return maintainer.miniExpandPending && maintainer.miniExpandBySync.load();
    });
    EXPECT_TRUE(syncPending);
    Gc().BatchFree(held, 32);
    EXPECT_FALSE(maintainer.NeedAsyncExpand(Gc()));
    ReleaseAdd();
    const bool completed = syncPending && WaitFor([&] { return finished.load(); });
    EXPECT_TRUE(completed);
    if (!completed) {
        maintainer.Stop(Gc());
    }
    requester.join();
    EXPECT_TRUE(allocated);
    EXPECT_TRUE(MiniExpanded(1, 1));
    EXPECT_EQ(0U, Snapshot().expandMiniFail);
    EXPECT_EQ(32U, Snapshot().miniFreeMinis);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_alloc_013)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(1, 1, true));
    failAdd_.store(true);
    const auto held = AllocateMinis(32);
    ASSERT_EQ(32U, held.size());
    ASSERT_TRUE(WaitFor([this] { return Snapshot().expandMiniFail > 0; }));
    Gc().maintainer_.Stop(Gc());
    ASSERT_EQ(0U, Snapshot().miniFreeMinis);
    MOCKER_CPP(&shrink::Maintainer::RequestExpandMini)
        .expects(exactly(RETRY_LIMIT))
        .with(any(), eq(shrink::ExpandWait::Async))
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    uintptr_t address = 0;
    EXPECT_FALSE(allocator_.Allocate(address));
    GlobalMockObject::verify();
    EXPECT_EQ(1U, Snapshot().miniResident);
    EXPECT_EQ(2U, AddAddresses().size());
    FreeMinis(held);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_alloc_013_PartialProgressResetsRetries)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(1, 1, true));
    Gc().maintainer_.Stop(Gc());
    shrink::FixedMiniBlock *replenish = nullptr;
    shrink::FixedMiniBlock *held = nullptr;
    ASSERT_EQ(MINI_BATCH, Gc().BatchAllocate(MINI_BATCH, shrink::BatchFill::AllowPartial, replenish));
    ASSERT_EQ(MINI_BATCH, Gc().BatchAllocate(MINI_BATCH, shrink::BatchFill::AllowPartial, held));
    ASSERT_EQ(0U, Snapshot().miniFreeMinis);
    std::set<shrink::FixedMiniBlock *> expected;
    auto *node = replenish;
    for (uint16_t i = 0; i < MINI_BATCH && node != nullptr; ++i, node = node->next) {
        expected.insert(node);
    }
    ASSERT_EQ(MINI_BATCH, expected.size());

    g_retryBatch = replenish;
    g_retryRequests = 0;
    MOCKER_CPP(&shrink::Maintainer::RequestExpandMini)
        .expects(exactly(REPLENISH_ROUND + 1 + RETRY_LIMIT))
        .will(invoke(ReplenishMiniOnRequest));
    shrink::FixedMiniBlock *partial = nullptr;
    const auto count = Gc().BatchAllocate(2 * MINI_BATCH, shrink::BatchFill::RequireFull, partial);
    GlobalMockObject::verify();
    EXPECT_EQ(MINI_BATCH, count);
    std::set<shrink::FixedMiniBlock *> actual;
    node = partial;
    for (uint32_t i = 0; i < count && node != nullptr; ++i, node = node->next) {
        actual.insert(node);
    }
    EXPECT_EQ(expected, actual);
    EXPECT_EQ(nullptr, g_retryBatch);
    EXPECT_EQ(REPLENISH_ROUND + 1 + RETRY_LIMIT, g_retryRequests);
    if (g_retryBatch != nullptr) {
        Gc().BatchFree(g_retryBatch, MINI_BATCH);
        g_retryBatch = nullptr;
    }
    if (count != 0) {
        Gc().BatchFree(partial, count);
    }
    Gc().BatchFree(held, MINI_BATCH);
    EXPECT_EQ(2U * MINI_BATCH, Snapshot().miniFreeMinis);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_free_001)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    const auto before = AvailableMinis();
    shrink::FixedPoolDumpData held;
    shrink::FixedPoolDumpData released;
    ASSERT_NO_FATAL_FAILURE(ExerciseMiniRelease(32, held, released));
    EXPECT_EQ(before, AvailableMinis());
    EXPECT_EQ(held.miniResident, released.miniResident);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_free_002)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    const uint64_t before = AvailableMinis();
    const auto addresses = AllocateMinis(16);
    ASSERT_EQ(16U, addresses.size());
    std::thread releaser([this, &addresses]() { FreeMinis(addresses); });
    releaser.join();
    EXPECT_EQ(before, AvailableMinis());
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_free_003)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    const uint64_t before = AvailableMinis();
    uintptr_t address = 0;
    ASSERT_TRUE(allocator_.Allocate(address));
    EXPECT_EQ(before - 1, AvailableMinis());
    allocator_.Free(address);
    EXPECT_EQ(before, AvailableMinis());
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_free_004)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    shrink::FixedPoolDumpData held;
    shrink::FixedPoolDumpData released;
    ASSERT_NO_FATAL_FAILURE(ExerciseMiniRelease(16, held, released));
    ASSERT_FALSE(held.tcs.empty());
    ASSERT_FALSE(released.tcs.empty());
    EXPECT_EQ(0U, held.tcs.front().alignedMinis);
    EXPECT_EQ(0U, released.tcs.front().unaligned);
    EXPECT_EQ(16U, released.tcs.front().alignedMinis);
    EXPECT_EQ(held.miniFreeMinis, released.miniFreeMinis);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_free_005)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    const auto before = AvailableMinis();
    const auto addresses = AllocateMinis(32);
    ASSERT_EQ(32U, addresses.size());
    for (size_t i = 0; i < 16; ++i) {
        allocator_.Free(addresses[i]);
        allocator_.Free(addresses[i + 16]);
    }
    EXPECT_EQ(before, AvailableMinis());
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_free_006)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    shrink::FixedPoolDumpData held;
    shrink::FixedPoolDumpData released;
    ASSERT_NO_FATAL_FAILURE(ExerciseMiniRelease(48, held, released));
    ASSERT_FALSE(released.tcs.empty());
    EXPECT_EQ(16U, released.tcs.front().alignedMinis);
    EXPECT_EQ(0U, released.tcs.front().unaligned);
    EXPECT_EQ(held.miniFreeMinis + 32, released.miniFreeMinis);
    EXPECT_EQ(64U, AvailableMinis());
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_shrink_001)
{
    constexpr uint16_t INITIAL_MINI_BLOCKS = 32;
    constexpr uint32_t MIN_RESIDENT = INITIAL_MINI_BLOCKS - 1;
    ASSERT_NO_FATAL_FAILURE(InitPool(INITIAL_MINI_BLOCKS, 1, false, MIN_RESIDENT, 1));
    Gc().maintainer_.Stop(Gc());
    const auto before = Snapshot();
    ASSERT_EQ(INITIAL_MINI_BLOCKS, before.miniResident);
    uintptr_t address = 0;
    ASSERT_TRUE(allocator_.Allocate(address));
    const auto afterAlloc = Snapshot();
    EXPECT_EQ(INITIAL_MINI_BLOCKS, afterAlloc.miniResident);
    EXPECT_EQ(before.highWater, afterAlloc.highWater);
    auto &target = Block(address);
    ASSERT_LT(target.address, before.highWater);
    ASSERT_EQ(shrink::BlockState::ACTIVE, target.state);
    allocator_.Free(address);
    allocator_.GetTC().UnInit();
    ASSERT_EQ(shrink::BlockState::FULL_FREE, target.state);

    RetireAt(target.fullFreeSinceMs + DECAY_MS);
    EXPECT_EQ(shrink::BlockState::RETIRED, target.state);
    const auto afterRetire = Snapshot();
    EXPECT_EQ(MIN_RESIDENT, afterRetire.miniResident);
    EXPECT_EQ(before.highWater, afterRetire.highWater);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_shrink_002)
{
    constexpr uint16_t INITIAL_MINI_BLOCKS = 32;
    constexpr uint32_t MINIS_PER_BLOCK = BLOCK_BYTES / (64U * SIZE_1K);
    constexpr uint32_t TEST_DECAY_MS = 20;
    constexpr uint32_t TEST_TICK_MS = 2;
    ASSERT_NO_FATAL_FAILURE(InitPool(INITIAL_MINI_BLOCKS, 1, false, 0, 0, TEST_DECAY_MS, TEST_TICK_MS));
    const auto before = Snapshot();
    ASSERT_EQ(INITIAL_MINI_BLOCKS, before.miniResident);

    constexpr uint32_t REQUEST_MINIS = INITIAL_MINI_BLOCKS * MINIS_PER_BLOCK + MINI_BATCH;
    const auto addresses = AllocateMinis(REQUEST_MINIS);
    ASSERT_EQ(REQUEST_MINIS, addresses.size());
    Gc().maintainer_.Stop(Gc());
    const auto expanded = Snapshot();
    ASSERT_EQ(INITIAL_MINI_BLOCKS + 1U, expanded.miniResident);
    const auto adds = AddAddresses();
    ASSERT_EQ(before.blocksCut + 1U, adds.size());
    auto &target = Block(addresses.back());
    const auto expandedAddress = target.address;
    ASSERT_EQ(adds.back(), expandedAddress);

    FreeMinis(addresses);
    allocator_.GetTC().UnInit();
    ASSERT_EQ(shrink::BlockState::FULL_FREE, target.state);
    Gc().shrink_.Remove(target);
    Gc().shrink_.Push(target);
    const auto idleStart = shrink::FixedGlobalCache::NowMs();
    for (auto *candidate = Gc().shrink_.candidateHead; candidate != nullptr; candidate = candidate->candNext) {
        candidate->fullFreeSinceMs = idleStart;
    }

    testing::internal::CaptureStdout();
    Gc().maintainer_.Start(Gc());
    const bool retired = WaitFor([this] { return Snapshot().miniFreeVa == 1; });
    Gc().maintainer_.Stop(Gc());
    const auto logs = testing::internal::GetCapturedStdout();
    ASSERT_TRUE(retired) << logs;

    const auto after = Snapshot();
    EXPECT_EQ(INITIAL_MINI_BLOCKS, after.miniResident);
    EXPECT_EQ(expanded.highWater, after.highWater);
    ASSERT_EQ(shrink::BlockState::RETIRED, target.state);
    ASSERT_EQ(1U, Gc().mini_.retiredVas.size());
    EXPECT_EQ(expandedAddress, Gc().blocks_[Gc().mini_.retiredVas.back()].address);
    unsigned char residency = 0;
    EXPECT_EQ(0, mincore(reinterpret_cast<void *>(expandedAddress), SIZE_4K, &residency));

    const auto idleMs = Gc().shrink_.claim.ageMs;
    EXPECT_GE(idleMs, TEST_DECAY_MS);
    const auto expectedLog = "[IOBUF_POOL] [shrink] mini pool: block " + std::to_string(target.blockIndex) +
        " idle=" + std::to_string(idleMs) + "ms >= decay=" + std::to_string(TEST_DECAY_MS) +
        "ms (all-free & block-pure), waterline: free_after_retire=32 >= max(min_free=0, 80% of resident=32)=26, "
        "resident=33 > min_resident; pool at claim: used=0 free=33 full_free=33";
    EXPECT_NE(std::string::npos, logs.find(expectedLog)) << logs;
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_shrink_003)
{
    shrink::ShrinkPolicy policy;
    policy.freeRatio = 80;
    shrink::ShrinkPoolUsage usage;
    usage.used = 8;
    usage.minResident = 32;
    usage.resident = 48;
    EXPECT_TRUE(shrink::ShrinkPlane::WaterlineAllows(usage, policy));
    usage.resident = 41;
    EXPECT_EQ(32U, shrink::ShrinkPlane::WaterlineThreshold(41, 0, 80));
    EXPECT_TRUE(shrink::ShrinkPlane::WaterlineAllows(usage, policy));
    usage.resident = 40;
    EXPECT_FALSE(shrink::ShrinkPlane::WaterlineAllows(usage, policy));
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_shrink_004)
{
    ASSERT_NO_FATAL_FAILURE(CheckSharedCooldown(false));
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_shrink_005)
{
    shrink::ShrinkPlane plane;
    shrink::MiniPool miniPool;
    shrink::MiniPoolEnv env;
    env.shrink = &plane;
    miniPool.Init(1, env);
    shrink::BlockMeta meta;
    meta.state = shrink::BlockState::FULL_FREE;
    meta.fullFreeSinceMs = 10;
    plane.Push(meta);
    miniPool.NoteBorrowFromFull(meta);
    EXPECT_EQ(nullptr, plane.candidateHead);
    miniPool.NoteReturnToFull(meta, 100);
    EXPECT_FALSE(shrink::ShrinkPlane::DecayAged(meta, 149, 50));
    EXPECT_TRUE(shrink::ShrinkPlane::DecayAged(meta, 150, 50));
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_shrink_007)
{
    ASSERT_NO_FATAL_FAILURE(InitPool(2, 1, false, 1, 1, DECAY_MS, 1000, 200, 0));
    Gc().maintainer_.Stop(Gc());
    uintptr_t held = 0;
    ASSERT_TRUE(allocator_.Allocate(held));
    allocator_.Free(held);
    const auto before = Snapshot();
    ASSERT_EQ(1U, before.miniUsed);
    ASSERT_EQ(shrink::BlockState::ACTIVE, Block(held).state);
    ASSERT_EQ(16U, Block(held).freeMinis);
    RetireAt(shrink::FixedGlobalCache::NowMs() + DECAY_MS);
    const auto after = Snapshot();
    ASSERT_EQ(1U, after.miniResident);
    ASSERT_EQ(1U, after.miniFreeVa);
    EXPECT_EQ(1U, after.miniUsed);
    const auto &retired = Gc().blocks_[Gc().mini_.retiredVas.back()];
    EXPECT_EQ(shrink::BlockState::RETIRED, retired.state);
    EXPECT_NE(Block(held).address, retired.address);
    EXPECT_EQ(shrink::BlockState::ACTIVE, Block(held).state);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_shrink_008)
{
    ASSERT_NO_FATAL_FAILURE(InitPool());
    Gc().maintainer_.Stop(Gc());
    const auto held = AllocateMinis(64);
    ASSERT_EQ(64U, held.size());
    ASSERT_TRUE(Gc().maintainer_.NeedAsyncExpand(Gc()));
    ASSERT_EQ(UBS_OK, Gc().maintainer_.DoExpandMini(Gc()));
    ASSERT_EQ(3U, Snapshot().miniResident);
    FreeMinis(held);
    allocator_.GetTC().UnInit();
    ASSERT_EQ(96U, Snapshot().miniFreeMinis);
    const auto ready = shrink::FixedGlobalCache::NowMs() + DECAY_MS;
    RetireAt(ready);
    ASSERT_EQ(2U, Snapshot().miniResident);
    RetireAt(ready + 200);
    EXPECT_EQ(2U, Snapshot().miniResident);
    EXPECT_EQ(2U, Snapshot().miniMinResident);
    EXPECT_EQ(1U, Snapshot().shrinkMiniTotal);
}

TEST_F(MemoryShrinkTcTest, TC_brpc_func_TC_shrink_010)
{
    uintptr_t expanded = 0;
    ASSERT_NO_FATAL_FAILURE(PrepareRetiredExpansion(expanded));
    const auto before = Snapshot();
    const auto held = AllocateMinis(32);
    ASSERT_EQ(32U, held.size());
    ASSERT_TRUE(Gc().maintainer_.NeedAsyncExpand(Gc()));
    const auto addsBeforeReuse = AddAddresses().size();
    ASSERT_EQ(UBS_OK, Gc().maintainer_.DoExpandMini(Gc()));
    const auto addsAfterReuse = AddAddresses();
    ASSERT_EQ(addsBeforeReuse + 1, addsAfterReuse.size());
    EXPECT_EQ(expanded, addsAfterReuse[addsBeforeReuse]);
    EXPECT_EQ(before.highWater, Snapshot().highWater);
    EXPECT_EQ(before.miniResident + 1, Snapshot().miniResident);
    EXPECT_EQ(0U, Snapshot().miniFreeVa);
    EXPECT_EQ(shrink::BlockState::FULL_FREE, Block(expanded).state);
    const auto extra = AllocateMinis(16);
    ASSERT_EQ(16U, extra.size());
    for (auto address : extra) {
        EXPECT_EQ(expanded, Block(address).address);
    }
    FreeMinis(extra);
    FreeMinis(held);
}
