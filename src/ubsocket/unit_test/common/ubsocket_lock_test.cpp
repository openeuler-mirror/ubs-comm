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
#include <gtest/gtest.h>
#include <pthread.h>
#include <semaphore.h>

#include <cerrno>

#include "common/ubsocket_lock.h"

using namespace ock::ubs;

namespace {
u_mutex_t g_extMutexToken = nullptr;
u_rw_lock_t g_extRwLockToken = nullptr;
u_semaphore_t g_extSemToken = nullptr;

u_mutex_t *ExtLockCreate(u_mutex_type_t)
{
    return &g_extMutexToken;
}

int ExtLockDestroy(u_mutex_t *)
{
    return 0;
}

int ExtLockLock(u_mutex_t *)
{
    return 0;
}

int ExtLockUnlock(u_mutex_t *)
{
    return 0;
}

int ExtLockTryLock(u_mutex_t *)
{
    return 0;
}

u_rw_lock_t *ExtRwLockCreate()
{
    return &g_extRwLockToken;
}

int ExtRwLockDestroy(u_rw_lock_t *)
{
    return 0;
}

int ExtRwLockRead(u_rw_lock_t *)
{
    return 0;
}

int ExtRwLockWrite(u_rw_lock_t *)
{
    return 0;
}

int ExtRwLockUnlock(u_rw_lock_t *)
{
    return 0;
}

int ExtRwLockTryRead(u_rw_lock_t *)
{
    return 0;
}

int ExtRwLockTryWrite(u_rw_lock_t *)
{
    return 0;
}

u_semaphore_t *ExtSemCreate()
{
    return &g_extSemToken;
}

int ExtSemDestroy(u_semaphore_t *)
{
    return 0;
}

int ExtSemInit(u_semaphore_t *, int, unsigned int)
{
    return 0;
}

int ExtSemWait(u_semaphore_t *)
{
    return 0;
}

int ExtSemPost(u_semaphore_t *)
{
    return 0;
}
} // namespace

class UbsocketLockTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        (void)LockRegistry::RegisterDefaultOps();
    }

    void TearDown() override
    {
        (void)LockRegistry::RegisterDefaultOps();
    }
};

TEST_F(UbsocketLockTest, RegisterLockOpsValidatesAndAcceptsExternal)
{
    EXPECT_EQ(UBS_INVALID_PARAM, LockRegistry::RegisterLockOps(nullptr));

    u_external_lock_ops_t incomplete{};
    EXPECT_EQ(UBS_INVALID_PARAM, LockRegistry::RegisterLockOps(&incomplete));

    u_external_lock_ops_t ops{.create = ExtLockCreate,
                              .destroy = ExtLockDestroy,
                              .lock = ExtLockLock,
                              .unlock = ExtLockUnlock,
                              .try_lock = ExtLockTryLock};
    EXPECT_EQ(UBS_OK, LockRegistry::RegisterLockOps(&ops));
    EXPECT_EQ(UBS_OK, LockRegistry::LOCK_OPS.lock(nullptr));
    EXPECT_EQ(0, LockRegistry::LOCK_OPS.try_lock(nullptr));
}

TEST_F(UbsocketLockTest, RegisterRwLockOpsValidatesAndAcceptsExternal)
{
    EXPECT_EQ(UBS_INVALID_PARAM, LockRegistry::RegisterRwLockOps(nullptr));

    u_external_rw_lock_ops_t incomplete{};
    EXPECT_EQ(UBS_INVALID_PARAM, LockRegistry::RegisterRwLockOps(&incomplete));

    u_external_rw_lock_ops_t ops{.create = ExtRwLockCreate,
                                 .destroy = ExtRwLockDestroy,
                                 .lock_read = ExtRwLockRead,
                                 .lock_write = ExtRwLockWrite,
                                 .unlock_rw = ExtRwLockUnlock,
                                 .try_lock_read = ExtRwLockTryRead,
                                 .try_lock_write = ExtRwLockTryWrite};
    EXPECT_EQ(UBS_OK, LockRegistry::RegisterRwLockOps(&ops));
    EXPECT_EQ(UBS_OK, LockRegistry::RW_LOCK_OPS.lock_read(nullptr));
}

TEST_F(UbsocketLockTest, RegisterSemOpsValidatesAndAcceptsExternal)
{
    EXPECT_EQ(UBS_INVALID_PARAM, LockRegistry::RegisterSemOps(nullptr));

    u_external_semaphore_ops_t incomplete{};
    EXPECT_EQ(UBS_INVALID_PARAM, LockRegistry::RegisterSemOps(&incomplete));

    u_external_semaphore_ops_t ops{
        .create = ExtSemCreate, .destroy = ExtSemDestroy, .init = ExtSemInit, .wait = ExtSemWait, .post = ExtSemPost};
    EXPECT_EQ(UBS_OK, LockRegistry::RegisterSemOps(&ops));
    EXPECT_EQ(0, LockRegistry::SEM_OPS.post(nullptr));
}

TEST_F(UbsocketLockTest, DefaultLockOpsLifecycleAndNullHandling)
{
    EXPECT_EQ(UBS_OK, LockRegistry::RegisterDefaultOps());
    auto &ops = LockRegistry::LOCK_OPS;
    ASSERT_NE(nullptr, ops.create);
    ASSERT_NE(nullptr, ops.destroy);
    ASSERT_NE(nullptr, ops.lock);
    ASSERT_NE(nullptr, ops.unlock);
    ASSERT_NE(nullptr, ops.try_lock);

    u_mutex_t *exclusive = ops.create(LT_EXCLUSIVE);
    ASSERT_NE(nullptr, exclusive);
    EXPECT_EQ(0, ops.lock(exclusive));
    EXPECT_NE(0, ops.try_lock(exclusive)); /* already held by this thread */
    EXPECT_EQ(0, ops.unlock(exclusive));
    EXPECT_EQ(0, ops.try_lock(exclusive));
    EXPECT_EQ(0, ops.unlock(exclusive));
    EXPECT_EQ(0, ops.destroy(exclusive));

    u_mutex_t *recursive = ops.create(LT_RECURSIVE);
    ASSERT_NE(nullptr, recursive);
    EXPECT_EQ(0, ops.lock(recursive));
    EXPECT_EQ(0, ops.try_lock(recursive));
    EXPECT_EQ(0, ops.unlock(recursive));
    EXPECT_EQ(0, ops.unlock(recursive));
    EXPECT_EQ(0, ops.destroy(recursive));

    EXPECT_EQ(-1, ops.destroy(nullptr));
    EXPECT_EQ(-1, ops.lock(nullptr));
    EXPECT_EQ(-1, ops.unlock(nullptr));
    EXPECT_EQ(-1, ops.try_lock(nullptr));
}

TEST_F(UbsocketLockTest, LockerRaiiAndIdempotentUnlock)
{
    u_mutex_t *mutex = LockRegistry::LOCK_OPS.create(LT_EXCLUSIVE);
    ASSERT_NE(nullptr, mutex);
    {
        Locker locker(mutex);
        locker.Unlock();
        locker.Unlock(); /* idempotent */
    }
    EXPECT_EQ(0, LockRegistry::LOCK_OPS.destroy(mutex));
}

TEST_F(UbsocketLockTest, RwLockLifecycleAndRaii)
{
    auto &ops = LockRegistry::RW_LOCK_OPS;
    u_rw_lock_t *rwlock = ops.create();
    ASSERT_NE(nullptr, rwlock);

    {
        ReadLocker readLocker(rwlock);
        readLocker.Unlock();
        readLocker.Unlock();
    }
    {
        WriteLocker writeLocker(rwlock);
        writeLocker.Unlock();
        writeLocker.Unlock();
    }
    EXPECT_EQ(0, ops.lock_read(rwlock));
    EXPECT_EQ(0, ops.unlock_rw(rwlock));
    EXPECT_EQ(0, ops.lock_write(rwlock));
    EXPECT_EQ(0, ops.unlock_rw(rwlock));
    EXPECT_EQ(0, ops.try_lock_read(rwlock));
    EXPECT_EQ(0, ops.unlock_rw(rwlock));
    EXPECT_EQ(0, ops.try_lock_write(rwlock));
    EXPECT_EQ(0, ops.unlock_rw(rwlock));

    EXPECT_EQ(-1, ops.destroy(nullptr));
    EXPECT_EQ(-1, ops.lock_read(nullptr));
    EXPECT_EQ(-1, ops.lock_write(nullptr));
    EXPECT_EQ(-1, ops.unlock_rw(nullptr));
    EXPECT_EQ(-1, ops.try_lock_read(nullptr));
    EXPECT_EQ(-1, ops.try_lock_write(nullptr));
    EXPECT_EQ(0, ops.destroy(rwlock));
}

TEST_F(UbsocketLockTest, SemaphoreLifecycleAndNullHandling)
{
    auto &ops = LockRegistry::SEM_OPS;
    u_semaphore_t *sem = ops.create();
    ASSERT_NE(nullptr, sem);
    EXPECT_EQ(0, ops.init(sem, 0, 1));
    EXPECT_EQ(0, ops.wait(sem));
    EXPECT_EQ(0, ops.post(sem));
    EXPECT_EQ(0, ops.destroy(sem));

    EXPECT_EQ(-1, ops.destroy(nullptr));
    EXPECT_EQ(-1, ops.init(nullptr, 0, 1));
    EXPECT_EQ(-1, ops.wait(nullptr));
    EXPECT_EQ(-1, ops.post(nullptr));
}
