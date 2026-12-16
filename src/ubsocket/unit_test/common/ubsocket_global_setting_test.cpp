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

#include <cstdlib>
#include <map>
#include <string>
#include <utility>

#include "common/ubsocket_global_setting.h"

using namespace ock::ubs;

namespace {
const char *g_envNames[] = {"UBS_CONNECTS_MODE",
                            "UBS_ASYNC_EPOLL_WAIT_THREAD_COUNT",
                            "UBS_CONNECTS_POLL_THREAD_NUM",
                            "UBSOCKET_SERVER_ASYNC_HANDLER_NUM",
                            "UBS_PROF_ENABLE",
                            "UBS_PROF_MODE",
                            "UBS_PROF_DUMP_INTERVAL_MIN",
                            "UBS_PROF_DUMP_FILE_PATH",
                            "UBS_STAT_FILE_PATH",
                            "UBS_PORT_COOLDOWN_SEC",
                            "UBS_PRE_ALLOC_SYSTEM_FD_NUM",
                            "UBS_DIRECT_IO_ENABLE"};

const char *ENV_ASYNC_EPOLL = "UBS_ASYNC_EPOLL_WAIT_THREAD_COUNT";
const char *ENV_CONNECTS_MODE = "UBS_CONNECTS_MODE";
const char *ENV_PROF_DUMP_PATH = "UBS_PROF_DUMP_FILE_PATH";
const char *ENV_PROF_INTERVAL_MIN = "UBS_PROF_DUMP_INTERVAL_MIN";
} // namespace

class UbsocketGlobalSettingTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        for (const char *name : g_envNames) {
            const char *value = getenv(name);
            savedEnv_.emplace(name, std::make_pair(value != nullptr, value == nullptr ? "" : value));
            unsetenv(name);
        }
        GlobalSetting::AddRules();
    }

    void TearDown() override
    {
        for (const auto &item : savedEnv_) {
            if (item.second.first) {
                setenv(item.first.c_str(), item.second.second.c_str(), 1);
            } else {
                unsetenv(item.first.c_str());
            }
        }
        GlobalSetting::UBS_ALLOWED_PROTOCOL = savedAllowedProtocol_;
        GlobalSetting::UBS_NATIVE_TCP_MODE = false;
        GlobalSetting::UBS_DIRECT_IO_ENABLE = false;
        GlobalSetting::UBS_CONNECTS_MODE = ConnMode::FULL_ASYNC;
        GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM = savedPollThreadNum_;
        GlobalSetting::UBS_PROF_ENABLE = false;
        GlobalSetting::UBS_PROF_MODE = "fast";
        GlobalSetting::UBS_PROF_DUMP_INTERVAL_MIN = 1;
        GlobalSetting::UBS_PROF_DUMP_PATH = "/tmp/ubsocket/profiling";
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        GlobalSetting::UBS_SPLIT_TRACE_BUF_CAPACITY = 65535;
        GlobalSetting::UBS_SPLIT_TRACE_DRAIN_INTERVAL_MS = 10;
        GlobalSetting::UBS_STAT_FILE_PATH = savedStatPath_;
        GlobalSetting::UBS_PORT_COOLDOWN_SEC = 60;
        GlobalSetting::UBS_PRE_ALLOC_SYSTEM_FD_NUM = 45000;
    }

    static void SetEnv(const char *name, const std::string &value)
    {
        ASSERT_EQ(0, setenv(name, value.c_str(), 1));
    }

    std::map<std::string, std::pair<bool, std::string>> savedEnv_;
    uint32_t savedAllowedProtocol_ = GlobalSetting::UBS_ALLOWED_PROTOCOL;
    uint32_t savedPollThreadNum_ = GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM;
    std::string savedStatPath_ = GlobalSetting::UBS_STAT_FILE_PATH;
};

TEST_F(UbsocketGlobalSettingTest, ConnModeConversionsAndGetters)
{
    EXPECT_EQ(ConnMode::SYNC, GlobalSetting::ConnModeFromStr("sync"));
    EXPECT_EQ(ConnMode::HALF_ASYNC, GlobalSetting::ConnModeFromStr("half_async"));
    EXPECT_EQ(ConnMode::FULL_ASYNC, GlobalSetting::ConnModeFromStr("full_async"));
    EXPECT_EQ(ConnMode::FULL_ASYNC, GlobalSetting::ConnModeFromStr("unknown"));

    EXPECT_STREQ("sync", GlobalSetting::ConnModeToStr(ConnMode::SYNC));
    EXPECT_STREQ("half_async", GlobalSetting::ConnModeToStr(ConnMode::HALF_ASYNC));
    EXPECT_STREQ("full_async", GlobalSetting::ConnModeToStr(ConnMode::FULL_ASYNC));
    EXPECT_STREQ("full_async", GlobalSetting::ConnModeToStr(static_cast<ConnMode>(99)));

    GlobalSetting::UBS_CONNECTS_MODE = ConnMode::SYNC;
    EXPECT_EQ(ConnMode::SYNC, GlobalSetting::GetConnMode());
    EXPECT_FALSE(GlobalSetting::ClientAsyncConnectEnabled());
    GlobalSetting::UBS_CONNECTS_MODE = ConnMode::HALF_ASYNC;
    EXPECT_FALSE(GlobalSetting::ClientAsyncConnectEnabled());
    GlobalSetting::UBS_CONNECTS_MODE = ConnMode::FULL_ASYNC;
    EXPECT_TRUE(GlobalSetting::ClientAsyncConnectEnabled());

    EXPECT_EQ(0, GlobalSetting::GetTxDepth());
}

TEST_F(UbsocketGlobalSettingTest, ValidatorNumberRuleAndGetEnvInt)
{
    auto &validator = Validator::Instance();
    /* UBS_PROF_DUMP_INTERVAL_MIN 规则范围 1..5 */
    EXPECT_TRUE(validator.Validate(ENV_PROF_INTERVAL_MIN, static_cast<int64_t>(1)));
    EXPECT_FALSE(validator.Validate(ENV_PROF_INTERVAL_MIN, static_cast<int64_t>(0)));
    EXPECT_FALSE(validator.Validate(ENV_PROF_INTERVAL_MIN, static_cast<int64_t>(6)));
    EXPECT_FALSE(validator.Validate("no_such_key", static_cast<int64_t>(1)));
    /* 已废弃的 async-epoll 配置不再注册规则 */
    EXPECT_FALSE(validator.Validate(ENV_ASYNC_EPOLL, static_cast<int64_t>(1)));

    int64_t value = 0;
    EXPECT_FALSE(GlobalSetting::GetEnv(ENV_CONNECTS_MODE, value));

    SetEnv(ENV_CONNECTS_MODE, "42");
    EXPECT_TRUE(GlobalSetting::GetEnv(ENV_CONNECTS_MODE, value));
    EXPECT_EQ(42, value);

    SetEnv(ENV_CONNECTS_MODE, "not-a-number");
    EXPECT_FALSE(GlobalSetting::GetEnv(ENV_CONNECTS_MODE, value));

    SetEnv(ENV_PROF_INTERVAL_MIN, "5");
    value = 0;
    EXPECT_TRUE(GlobalSetting::GetEnvAndValidate(ENV_PROF_INTERVAL_MIN, value));
    EXPECT_EQ(5, value);

    SetEnv(ENV_PROF_INTERVAL_MIN, "6");
    EXPECT_FALSE(GlobalSetting::GetEnvAndValidate(ENV_PROF_INTERVAL_MIN, value));

    unsetenv(ENV_PROF_INTERVAL_MIN);
    EXPECT_FALSE(GlobalSetting::GetEnvAndValidate(ENV_PROF_INTERVAL_MIN, value));
}

TEST_F(UbsocketGlobalSettingTest, GetEnvFloatAndString)
{
    float floatValue = 0.0F;
    EXPECT_FALSE(GlobalSetting::GetEnv(ENV_CONNECTS_MODE, floatValue));
    SetEnv(ENV_CONNECTS_MODE, "2");
    EXPECT_TRUE(GlobalSetting::GetEnv(ENV_CONNECTS_MODE, floatValue));
    EXPECT_FLOAT_EQ(2.0F, floatValue);
    SetEnv(ENV_CONNECTS_MODE, "2.5x");
    EXPECT_FALSE(GlobalSetting::GetEnv(ENV_CONNECTS_MODE, floatValue));

    std::string stringValue;
    unsetenv(ENV_CONNECTS_MODE);
    EXPECT_FALSE(GlobalSetting::GetEnv(ENV_CONNECTS_MODE, stringValue));
    SetEnv(ENV_CONNECTS_MODE, "hello");
    EXPECT_TRUE(GlobalSetting::GetEnv(ENV_CONNECTS_MODE, stringValue));
    EXPECT_EQ("hello", stringValue);
}

TEST_F(UbsocketGlobalSettingTest, GetEnvAndValidateNotEmptyRule)
{
    std::string value;
    SetEnv(ENV_PROF_DUMP_PATH, "/tmp/ubsocket/dump");
    EXPECT_TRUE(GlobalSetting::GetEnvAndValidateNotEmpty(ENV_PROF_DUMP_PATH, value));
    EXPECT_EQ("/tmp/ubsocket/dump", value);

    SetEnv(ENV_PROF_DUMP_PATH, "");
    EXPECT_FALSE(GlobalSetting::GetEnvAndValidateNotEmpty(ENV_PROF_DUMP_PATH, value));

    SetEnv(ENV_PROF_DUMP_PATH, std::string(UBSOCKET_DUMP_PATH_LEN_MAX + 1, 'a'));
    EXPECT_FALSE(GlobalSetting::GetEnvAndValidateNotEmpty(ENV_PROF_DUMP_PATH, value));

    unsetenv(ENV_PROF_DUMP_PATH);
    EXPECT_FALSE(GlobalSetting::GetEnvAndValidateNotEmpty(ENV_PROF_DUMP_PATH, value));
}

TEST_F(UbsocketGlobalSettingTest, LoadEnvAppliesRuledValuesAndRejectsInvalid)
{
    SetEnv("UBS_CONNECTS_MODE", "half_async");
    SetEnv("UBS_CONNECTS_POLL_THREAD_NUM", "3");
    SetEnv("UBS_PROF_ENABLE", "true");
    SetEnv("UBS_PROF_MODE", "ext");
    SetEnv("UBS_PROF_DUMP_INTERVAL_MIN", "2");
    SetEnv("UBS_PROF_DUMP_FILE_PATH", "/tmp/ubsocket/dump");
    SetEnv("UBS_STAT_FILE_PATH", "/tmp/ubsocket/stat");
    SetEnv("UBS_PORT_COOLDOWN_SEC", "5");
    SetEnv("UBS_PRE_ALLOC_SYSTEM_FD_NUM", "128");
    SetEnv("UBS_DIRECT_IO_ENABLE", "true");

    ASSERT_EQ(UBS_OK, GlobalSetting::LoadEnv());
    EXPECT_EQ(ConnMode::HALF_ASYNC, GlobalSetting::UBS_CONNECTS_MODE);
    EXPECT_EQ(3U, GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM);
    EXPECT_TRUE(GlobalSetting::UBS_PROF_ENABLE);
    EXPECT_EQ("ext", GlobalSetting::UBS_PROF_MODE);
    EXPECT_EQ(2, GlobalSetting::UBS_PROF_DUMP_INTERVAL_MIN);
    EXPECT_EQ("/tmp/ubsocket/dump", GlobalSetting::UBS_PROF_DUMP_PATH);
    EXPECT_EQ("/tmp/ubsocket/stat", GlobalSetting::UBS_STAT_FILE_PATH);
    EXPECT_EQ(5U, GlobalSetting::UBS_PORT_COOLDOWN_SEC);
    EXPECT_EQ(128U, GlobalSetting::UBS_PRE_ALLOC_SYSTEM_FD_NUM);
    EXPECT_TRUE(GlobalSetting::UBS_DIRECT_IO_ENABLE);

    /* invalid value is rejected and the previous value is kept */
    SetEnv("UBS_CONNECTS_MODE", "bogus");
    ASSERT_EQ(UBS_OK, GlobalSetting::LoadEnv());
    EXPECT_EQ(ConnMode::HALF_ASYNC, GlobalSetting::UBS_CONNECTS_MODE);

    /* 已废弃的 handler-num key 不再被读取：统一 key 缺失时保持原值 */
    unsetenv("UBS_CONNECTS_POLL_THREAD_NUM");
    SetEnv("UBSOCKET_SERVER_ASYNC_HANDLER_NUM", "6");
    ASSERT_EQ(UBS_OK, GlobalSetting::LoadEnv());
    EXPECT_EQ(3U, GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM);
}

TEST_F(UbsocketGlobalSettingTest, VerifySettingEnablesNativeTcpOnlyForTcpProtocol)
{
    GlobalSetting::UBS_ALLOWED_PROTOCOL = UBS_PROTOCOL_TCP;
    GlobalSetting::UBS_NATIVE_TCP_MODE = false;
    EXPECT_EQ(UBS_OK, GlobalSetting::VerifySetting());
    EXPECT_TRUE(GlobalSetting::UBS_NATIVE_TCP_MODE);

    GlobalSetting::UBS_ALLOWED_PROTOCOL = UBS_PROTOCOL_UB_RM_RTP;
    GlobalSetting::UBS_NATIVE_TCP_MODE = false;
    EXPECT_EQ(UBS_OK, GlobalSetting::VerifySetting());
    EXPECT_FALSE(GlobalSetting::UBS_NATIVE_TCP_MODE);
}

TEST_F(UbsocketGlobalSettingTest, AddRulesDumpAndRequiredFlags)
{
    EXPECT_FALSE(Validator::Instance().Required(ENV_PROF_INTERVAL_MIN));
    const std::string dump = Validator::Instance().DumpString();
    EXPECT_NE(std::string::npos, dump.find(ENV_PROF_INTERVAL_MIN));
    EXPECT_NE(std::string::npos, dump.find(ENV_CONNECTS_MODE));
    EXPECT_NE(std::string::npos, dump.find(ENV_PROF_DUMP_PATH));
}

/* SplitTraceLevelFromStr 定义在 ubsocket_global_setting.cpp, 无头文件声明 */
namespace ock::ubs {
SplitTraceLevel SplitTraceLevelFromStr(const std::string &env_str) noexcept;
}

namespace {
constexpr uint32_t STAT_INTERVAL_VALID = 30;
constexpr uint32_t PORT_COOLDOWN_VALID = 10;
constexpr uint32_t PRE_ALLOC_FD_VALID = 100;
} // namespace

TEST_F(UbsocketGlobalSettingTest, UrmaProtocolRequestedByEnv_NoEnv_ReturnsFalse)
{
    EXPECT_FALSE(GlobalSetting::UrmaProtocolRequestedByEnv());
}

TEST_F(UbsocketGlobalSettingTest, UrmaProtocolRequestedByEnv_TcpOnly_ReturnsFalse)
{
    SetEnv("UBS_ALLOWED_PROTOCOL", "tcp");
    EXPECT_FALSE(GlobalSetting::UrmaProtocolRequestedByEnv());
}

TEST_F(UbsocketGlobalSettingTest, UrmaProtocolRequestedByEnv_RmRtp_ReturnsTrue)
{
    SetEnv("UBS_ALLOWED_PROTOCOL", "ub_rm_rtp");
    EXPECT_TRUE(GlobalSetting::UrmaProtocolRequestedByEnv());
}

TEST_F(UbsocketGlobalSettingTest, UrmaProtocolRequestedByEnv_RcRtpMixedCase_ReturnsTrue)
{
    /* '|' 连接 + 大小写不敏感 */
    SetEnv("UBS_ALLOWED_PROTOCOL", "UB_RC_RTP|Tcp");
    EXPECT_TRUE(GlobalSetting::UrmaProtocolRequestedByEnv());
}

TEST_F(UbsocketGlobalSettingTest, UrmaProtocolRequestedByEnv_UnknownTokens_ReturnsFalse)
{
    SetEnv("UBS_ALLOWED_PROTOCOL", "foo|bar");
    EXPECT_FALSE(GlobalSetting::UrmaProtocolRequestedByEnv());
}

TEST_F(UbsocketGlobalSettingTest, SplitTraceLevelFromStr_EmptyOrSpaces_ReturnsNone)
{
    EXPECT_EQ(SplitTraceLevel::LEVEL_NONE, SplitTraceLevelFromStr(""));
    EXPECT_EQ(SplitTraceLevel::LEVEL_NONE, SplitTraceLevelFromStr(" \t "));
}

TEST_F(UbsocketGlobalSettingTest, SplitTraceLevelFromStr_SingleToken_ReturnsLevel)
{
    EXPECT_EQ(SplitTraceLevel::LEVEL_UBSOCKET, SplitTraceLevelFromStr("ubsocket"));
    EXPECT_EQ(SplitTraceLevel::LEVEL_URMA, SplitTraceLevelFromStr(" urma "));
}

TEST_F(UbsocketGlobalSettingTest, SplitTraceLevelFromStr_TwoTokens_ReturnsBitmask)
{
    EXPECT_EQ(SplitTraceLevel::LEVEL_ALL, SplitTraceLevelFromStr("ubsocket,urma"));
}

TEST_F(UbsocketGlobalSettingTest, SplitTraceLevelFromStr_AllToken_ReturnsAll)
{
    EXPECT_EQ(SplitTraceLevel::LEVEL_ALL, SplitTraceLevelFromStr("all"));
}

TEST_F(UbsocketGlobalSettingTest, SplitTraceLevelFromStr_EmptyTokenSkipped_ReturnsBoth)
{
    /* 连续逗号产生的空串被跳过, 前后空格被裁剪 */
    EXPECT_EQ(SplitTraceLevel::LEVEL_ALL, SplitTraceLevelFromStr("ubsocket,,urma,"));
}

TEST_F(UbsocketGlobalSettingTest, SplitTraceLevelFromStr_UnknownOnly_FallsBackToAll)
{
    EXPECT_EQ(SplitTraceLevel::LEVEL_ALL, SplitTraceLevelFromStr("foo,bar"));
}

TEST_F(UbsocketGlobalSettingTest, LoadEnv_AppliesProtocolStatAndIoSettings)
{
    SetEnv("UBS_ALLOWED_PROTOCOL", "ub_rm_rtp|tcp");
    SetEnv("UBS_STAT_EXPORT_ENABLE", "true");
    SetEnv("UBS_STAT_INTERVAL", "30");
    SetEnv("UBS_STAT_FILE_PATH", "/tmp/ubsocket_ut_stat");
    SetEnv("UBS_PORT_COOLDOWN_SEC", "10");
    SetEnv("UBS_PRE_ALLOC_SYSTEM_FD_NUM", "100");
    SetEnv("UBS_DIRECT_IO_ENABLE", "true");

    EXPECT_EQ(UBS_OK, GlobalSetting::LoadEnv());
    EXPECT_NE(0U, GlobalSetting::UBS_ALLOWED_PROTOCOL & UBS_PROTOCOL_UB_RM_RTP);
    EXPECT_TRUE(GlobalSetting::UBS_STAT_EXPORT_ENABLE);
    EXPECT_EQ(STAT_INTERVAL_VALID, GlobalSetting::UBS_STAT_INTERVAL);
    EXPECT_EQ("/tmp/ubsocket_ut_stat", GlobalSetting::UBS_STAT_FILE_PATH);
    EXPECT_EQ(PORT_COOLDOWN_VALID, GlobalSetting::UBS_PORT_COOLDOWN_SEC);
    EXPECT_EQ(PRE_ALLOC_FD_VALID, GlobalSetting::UBS_PRE_ALLOC_SYSTEM_FD_NUM);
    EXPECT_TRUE(GlobalSetting::UBS_DIRECT_IO_ENABLE);

    /* 恢复全局状态, 防止污染后续用例 */
    GlobalSetting::UBS_STAT_EXPORT_ENABLE = false;
    GlobalSetting::UBS_DIRECT_IO_ENABLE = false;
    GlobalSetting::UBS_ALLOWED_PROTOCOL = savedAllowedProtocol_;
    GlobalSetting::UBS_STAT_INTERVAL = 1;
    GlobalSetting::UBS_STAT_FILE_PATH = savedStatPath_;
    GlobalSetting::UBS_PORT_COOLDOWN_SEC = 60;
    GlobalSetting::UBS_PRE_ALLOC_SYSTEM_FD_NUM = 45000;
}
