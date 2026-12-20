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
