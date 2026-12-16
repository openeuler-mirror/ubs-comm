/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-hcom is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include <gtest/gtest.h>

#include <cerrno>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include <mockcpp/mockcpp.hpp>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_logger.h"
#include "common/ubsocket_thread_pool.h"
#include "common/ubsocket_version.h"
#include "core/ubsocket_conn_reactor.h"
#include "core/urma/urma_backend.h"
#include "iobuf/expand_allocator/ubsocket_alloc_fixed_size.h"
#include "iobuf/ubsocket_zcopy_adapter.h"
#include "profiling/statistics/cli_server.h"
#include "profiling/statistics/stat_export_worker.h"
#include "ubsocket.h"
#include "under_api/dl_api.h"

/* ubsocket.cpp 中定义于 using-directive 之后, 符号在全局命名空间 */
void UbsocketEnsureAutoInit() noexcept;

using ock::ubs::GlobalSetting;
using ock::ubs::UBS_OK;

namespace {
constexpr int FAKE_LOG_LEVEL = 3;
constexpr size_t FAKE_IOBUF_SIZE = 64;

/* 外部锁/信号量/rpc-id 的最小合法 ops: 全部返回 0/静态哑对象, 使 init 的自定义注册路径可走通 */
int g_fakeLockObj = 0;
int g_fakeIobuf = 0;

void *FakeMutexCreate(u_mutex_type_t)
{
    return &g_fakeLockObj;
}

int FakeOpInt(void *)
{
    return 0;
}

void *FakeCreate()
{
    return &g_fakeLockObj;
}

int FakeSemInit(void *, int, unsigned int)
{
    return 0;
}

void *FakeGetRpcId()
{
    return nullptr;
}

void *FakeGetRpcTimestamp()
{
    return nullptr;
}

void FillExternalOps(u_init_options_t *options)
{
    static u_external_lock_ops_t lockOps{};
    static u_external_rw_lock_ops_t rwLockOps{};
    static u_external_semaphore_ops_t semOps{};
    static u_external_rpc_id_ops_t rpcIdOps{};

    lockOps.create = FakeMutexCreate;
    lockOps.destroy = FakeOpInt;
    lockOps.lock = FakeOpInt;
    lockOps.unlock = FakeOpInt;
    lockOps.try_lock = FakeOpInt;
    rwLockOps.create = FakeCreate;
    rwLockOps.destroy = FakeOpInt;
    rwLockOps.lock_read = FakeOpInt;
    rwLockOps.lock_write = FakeOpInt;
    rwLockOps.unlock_rw = FakeOpInt;
    rwLockOps.try_lock_read = FakeOpInt;
    rwLockOps.try_lock_write = FakeOpInt;
    semOps.create = FakeCreate;
    semOps.destroy = FakeOpInt;
    semOps.init = FakeSemInit;
    semOps.wait = FakeOpInt;
    semOps.post = FakeOpInt;
    rpcIdOps.get_rpc_id = FakeGetRpcId;
    rpcIdOps.get_rpc_call_timestamp = FakeGetRpcTimestamp;

    options->lock_ops = &lockOps;
    options->rw_lock_ops = &rwLockOps;
    options->sem_ops = &semOps;
    options->rpc_id_ops = &rpcIdOps;
}

int FakeExternalLog(int, const char *, const char *, int)
{
    return 0;
}

/* GetAllocator 打桩: 按标志返回 nullptr / 真实池, 规避重复 stub 覆盖问题 */
ock::ubs::urma::UrmaIoBufferPool *g_mockGetAllocatorRet = nullptr;

ock::ubs::urma::UrmaIoBufferPool *FakeGetAllocator()
{
    return g_mockGetAllocatorRet;
}

/* init 成功路径的全部重依赖挂载: Load/Backend/Profiling/线程池/CLI/统计导出 */
void MountInitMocks(bool profilingInitOk)
{
    MOCKER_CPP(&ock::ubs::urma::UrmaBackend::Init)
        .stubs()
        .will(returnValue(static_cast<ock::ubs::Result>(ock::ubs::UBS_OK)));
    MOCKER_CPP(&ock::ubs::urma::UrmaBackend::UnInit).stubs();
    MOCKER_CPP(&ock::ubs::urma::UrmaBackend::StopTxAckTimer).stubs();
    MOCKER_CPP(&ock::ubs::DlApi::Load).stubs().will(returnValue(static_cast<ock::ubs::Result>(ock::ubs::UBS_OK)));
    MOCKER(&ock::ubs::Profiling::Init).stubs().will(returnValue(profilingInitOk ? 0 : -1));
    MOCKER(&ock::ubs::Profiling::Uninit).stubs().will(returnValue(0));
    MOCKER(&ock::ubs::ConnDispatcher::Start).stubs().will(returnValue(static_cast<ock::ubs::Result>(ock::ubs::UBS_OK)));
    MOCKER_CPP(&ock::ubs::ConnDispatcher::Stop).stubs();
    MOCKER_CPP(&ock::ubs::ExecutorService::Start).stubs().will(returnValue(true));
    MOCKER_CPP(&ock::ubs::ExecutorService::Stop).stubs();
    MOCKER(&ock::ubs::CLIServer::Start).stubs();
    MOCKER(&ock::ubs::CLIServer::Stop).stubs();
    MOCKER(&ock::ubs::StatExportWorker::Start).stubs();
    MOCKER(&ock::ubs::StatExportWorker::Stop).stubs();
}
} /* namespace */

class UbsocketInitTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
    }

    void TearDown() override
    {
        GlobalMockObject::verify();
        errno = 0;
    }
};

/* POSIX 出口：入参 NULL 必须返回 -1 + EINVAL（不得透传 UBS_ERROR 的 -2147483647） */
TEST_F(UbsocketInitTest, InitOptions_NullOptions_ReturnsMinusOneEinval)
{
    EXPECT_EQ(-1, ubsocket_init_options(nullptr));
    EXPECT_EQ(EINVAL, errno);
}

/* POSIX 出口：入参 NULL 必须返回 -1 + EINVAL */
TEST_F(UbsocketInitTest, Init_NullOptions_ReturnsMinusOneEinval)
{
    EXPECT_EQ(-1, ubsocket_init(nullptr));
    EXPECT_EQ(EINVAL, errno);
}

/* init_options 默认值填充: 协议置 TCP, 外部 ops 全部清空 */
TEST_F(UbsocketInitTest, InitOptions_FillsTcpDefaults)
{
    u_init_options_t options{};
    options.allowed_protocol = 0xFFFFFFFFU;
    options.lock_ops = reinterpret_cast<u_external_lock_ops_t *>(&g_fakeLockObj);
    ASSERT_EQ(UBS_OK, ubsocket_init_options(&options));
    EXPECT_EQ(static_cast<uint32_t>(UBS_PROTOCOL_TCP), options.allowed_protocol);
    EXPECT_EQ(nullptr, options.lock_ops);
    EXPECT_EQ(nullptr, options.rw_lock_ops);
    EXPECT_EQ(nullptr, options.sem_ops);
    EXPECT_EQ(nullptr, options.rpc_id_ops);
}

/* 日志/版本出口: set_logger/set_log_level/version 不依赖 init 也可安全调用 */
TEST_F(UbsocketInitTest, Api_SetLoggerSetLogLevelAndVersion)
{
    EXPECT_EQ(UBS_OK, ubsocket_set_logger(FakeExternalLog));
    EXPECT_EQ(UBS_OK, ubsocket_set_log_level(FAKE_LOG_LEVEL)); /* 未 init: 后端 SetLogLevel 早退 */
    EXPECT_STREQ(UBS_LIB_VERSION, ubsocket_version());
    ubsocket_set_logger(nullptr);
    ubsocket_set_log_level(0);
}

TEST_F(UbsocketInitTest, IobufAllocate_UnknownProtocolReturnsNull)
{
    auto previous = GlobalSetting::UBS_ALLOWED_PROTOCOL;
    GlobalSetting::UBS_ALLOWED_PROTOCOL = UBS_PROTOCOL_TCP;
    EXPECT_EQ(nullptr, ubsocket_iobuf_allocate(FAKE_IOBUF_SIZE, 0));
    GlobalSetting::UBS_ALLOWED_PROTOCOL = previous;
}

TEST_F(UbsocketInitTest, IobufAllocateAndDeallocateWithRealPool)
{
    /* GetAllocator 返回 UrmaIoBufferPool*: 仿 stat_export_worker_test 用真实池承接 */
    auto pool = ock::ubs::MakeRef<ock::ubs::urma::UrmaIoBufferPool>();
    ock::ubs::allocator::FixedAllocatorOptions poolOptions;
    poolOptions.pool_space_start_tb = 100;
    poolOptions.pool_space_size_gb = 2;
    poolOptions.block_size_mb = 2;
    poolOptions.init_block_count = 1;
    poolOptions.mini_block_size_kb = 8;
    ASSERT_EQ(UBS_OK, pool->init(poolOptions, ock::ubs::MakeRef<ock::ubs::urma::UrmaContextPool>()));

    auto previous = GlobalSetting::UBS_ALLOWED_PROTOCOL;
    GlobalSetting::UBS_ALLOWED_PROTOCOL = UBS_PROTOCOL_UB_RM_RTP;

    /* 后端分配器为空(nullptr): 类型合法仍返回 nullptr; 释放时 g_zcopy 亦为空则静默返回 */
    MOCKER_CPP(&ock::ubs::urma::UrmaBackend::GetAllocator).stubs().will(invoke(FakeGetAllocator));
    EXPECT_EQ(nullptr, ubsocket_iobuf_allocate(FAKE_IOBUF_SIZE, 0));
    ubsocket_iobuf_deallocate(&g_fakeIobuf);

    /* 后端分配器就绪: 正常分配 */
    g_mockGetAllocatorRet = pool.Get();

    /* 首次: 类型合法 -> 从后端取分配器并分配 */
    void *ptr = ubsocket_iobuf_allocate(FAKE_IOBUF_SIZE, 0);
    EXPECT_NE(ptr, nullptr);
    /* 二次: g_zcopy_allocator 已缓存 -> 直接分配(取下一空闲 mini, 地址不同属正常语义) */
    void *ptr2 = ubsocket_iobuf_allocate(FAKE_IOBUF_SIZE, 0);
    EXPECT_NE(ptr2, nullptr);
    EXPECT_NE(ptr2, ptr);
    ubsocket_iobuf_deallocate(ptr2);

    /* 释放: nullptr 直接返回; conn buf pool 未就绪(null)时回落到零拷贝分配器 */
    ubsocket_iobuf_deallocate(nullptr);
    ubsocket_iobuf_deallocate(ptr);

    ock::ubs::g_zcopy_allocator = nullptr;
    GlobalSetting::UBS_ALLOWED_PROTOCOL = previous;
    pool->un_init();
}

/* init 成功全路径(FULL_ASYNC): 自定义锁 ops 注册 -> 后端 init(mock) -> Profiling -> CLI/统计导出开启
 * -> 幂等 init -> uninit 全逆序收尾 */
TEST_F(UbsocketInitTest, Init_FullAsyncSuccessIdempotentAndTeardown)
{
    MountInitMocks(true);
    GlobalSetting::UBS_PROF_ENABLE = true;
    GlobalSetting::UBS_STAT_EXPORT_ENABLE = true;
    GlobalSetting::UBS_CONNECTS_MODE = ock::ubs::ConnMode::FULL_ASYNC;

    u_init_options_t options{};
    FillExternalOps(&options);
    options.allowed_protocol = UBS_PROTOCOL_TCP; /* 非零: 显式覆盖 env 值 */
    ASSERT_EQ(UBS_OK, ubsocket_init(&options));
    EXPECT_TRUE(GlobalSetting::UBS_INITED);
    EXPECT_EQ(UBS_OK, ubsocket_init(&options)); /* 幂等: 已初始化直接返回 */

    ubsocket_uninit();
    /* 当前实现 uninit 不复位 INITED 标志: 断言锁定既有语义 */
    EXPECT_TRUE(GlobalSetting::UBS_INITED);
    GlobalSetting::UBS_INITED = false; /* 手动复位, 供后续用例重新走 init 全路径 */

    GlobalSetting::UBS_PROF_ENABLE = false;
    GlobalSetting::UBS_STAT_EXPORT_ENABLE = false;
    GlobalSetting::UBS_CONNECTS_MODE = ock::ubs::ConnMode::SYNC;
}

/* init 成功路径(HALF_ASYNC): ExecutorService 分支 + Profiling 初始化失败仅告警不阻断 */
TEST_F(UbsocketInitTest, Init_HalfAsyncProfilingFailAndTeardown)
{
    GlobalSetting::UBS_INITED = false;
    MountInitMocks(false);
    GlobalSetting::UBS_PROF_ENABLE = true;
    GlobalSetting::UBS_CONNECTS_MODE = ock::ubs::ConnMode::HALF_ASYNC;

    u_init_options_t options{};
    ASSERT_EQ(UBS_OK, ubsocket_init(&options));
    EXPECT_TRUE(GlobalSetting::UBS_INITED);

    ubsocket_uninit();
    GlobalSetting::UBS_INITED = false;
    GlobalSetting::UBS_PROF_ENABLE = false;
    GlobalSetting::UBS_CONNECTS_MODE = ock::ubs::ConnMode::SYNC;
}

/* init 失败路径: DlApi::Load 失败 -> -1 + EBADF */
TEST_F(UbsocketInitTest, Init_LoadFail_ReturnsMinusOneEbadf)
{
    GlobalSetting::UBS_INITED = false;
    MOCKER_CPP(&ock::ubs::DlApi::Load).stubs().will(returnValue(static_cast<ock::ubs::Result>(ock::ubs::UBS_ERROR)));

    u_init_options_t options{};
    EXPECT_EQ(-1, ubsocket_init(&options));
    EXPECT_EQ(EBADF, errno);
    EXPECT_FALSE(GlobalSetting::UBS_INITED);
}

/* init 失败路径: 后端 Init 失败 -> -1 */
TEST_F(UbsocketInitTest, Init_BackendInitFail_ReturnsMinusOne)
{
    GlobalSetting::UBS_INITED = false;
    MOCKER_CPP(&ock::ubs::DlApi::Load).stubs().will(returnValue(static_cast<ock::ubs::Result>(ock::ubs::UBS_OK)));
    MOCKER_CPP(&ock::ubs::urma::UrmaBackend::Init)
        .stubs()
        .will(returnValue(static_cast<ock::ubs::Result>(ock::ubs::UBS_ERROR)));

    u_init_options_t options{};
    EXPECT_EQ(-1, ubsocket_init(&options));
    EXPECT_FALSE(GlobalSetting::UBS_INITED);
}

/* init 降级路径: FULL_ASYNC 下建链线程池启动失败仅告警, init 继续 */
TEST_F(UbsocketInitTest, Init_ConnDispatcherStartFail_WarnsAndContinues)
{
    GlobalSetting::UBS_INITED = false;
    MountInitMocks(true);
    GlobalSetting::UBS_CONNECTS_MODE = ock::ubs::ConnMode::FULL_ASYNC;
    MOCKER(&ock::ubs::ConnDispatcher::Start)
        .stubs()
        .will(returnValue(static_cast<ock::ubs::Result>(ock::ubs::UBS_ERROR)));

    u_init_options_t options{};
    ASSERT_EQ(UBS_OK, ubsocket_init(&options));
    EXPECT_TRUE(GlobalSetting::UBS_INITED);
    ubsocket_uninit();
    GlobalSetting::UBS_INITED = false;
    GlobalSetting::UBS_CONNECTS_MODE = ock::ubs::ConnMode::SYNC;
}

/* init 降级路径: HALF_ASYNC 下 ExecutorService 启动失败仅告警, init 继续 */
TEST_F(UbsocketInitTest, Init_ExecutorServiceStartFail_WarnsAndContinues)
{
    GlobalSetting::UBS_INITED = false;
    MountInitMocks(true);
    GlobalSetting::UBS_CONNECTS_MODE = ock::ubs::ConnMode::HALF_ASYNC;
    MOCKER_CPP(&ock::ubs::ExecutorService::Start).stubs().will(returnValue(false));

    u_init_options_t options{};
    ASSERT_EQ(UBS_OK, ubsocket_init(&options));
    EXPECT_TRUE(GlobalSetting::UBS_INITED);
    ubsocket_uninit();
    GlobalSetting::UBS_INITED = false;
    GlobalSetting::UBS_CONNECTS_MODE = ock::ubs::ConnMode::SYNC;
}

/* 零侵入自动初始化: 未设置 UBS_ALLOWED_PROTOCOL 环境时探测门未武装, 直接透传 */
TEST_F(UbsocketInitTest, AutoInit_NotArmedIsNoop)
{
    UbsocketEnsureAutoInit();
    SUCCEED();
}
