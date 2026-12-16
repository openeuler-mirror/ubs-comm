/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 */

#include <gtest/gtest.h>

#include <climits>
#include <string>
#include <vector>

#include "cli/cli_args_parser.h"

using namespace ock::ubs;

namespace {

TEST(CLIArgsParserTest, Parse_ValidPid_ReturnsTrue)
{
    char prog[] = "ubstat";
    char cmd[] = "stat";
    char opt[] = "-p";
    char val[] = "1234";
    char *argv[] = {prog, cmd, opt, val};
    CLIArgsParser::ParsedArgs args;
    EXPECT_TRUE(CLIArgsParser::Parse(4, argv, args));
    EXPECT_EQ(1234, args.pid);
}

TEST(CLIArgsParserTest, Parse_IobufWithPidAndWatch_ReturnsTrue)
{
    char prog[] = "ubstat";
    char cmd[] = "iobuf";
    char opt[] = "-p";
    char val[] = "1234";
    char watch[] = "--watch";
    char *argv[] = {prog, cmd, opt, val, watch, nullptr};
    CLIArgsParser::ParsedArgs args;
    ASSERT_TRUE(CLIArgsParser::Parse(5, argv, args));
    EXPECT_EQ(CLICommand::IOBUF, args.command);
    EXPECT_EQ(1234, args.pid);
    EXPECT_TRUE(args.watch);
}

TEST(CLIArgsParserTest, Parse_MissingPid_ReturnsFalseForAllCommands)
{
    char prog[] = "ubstat";
    char stat[] = "stat";
    char iobuf[] = "iobuf";
    char delay[] = "delay";
    for (auto *command : {stat, iobuf, delay}) {
        char *argv[] = {prog, command, nullptr};
        CLIArgsParser::ParsedArgs args;
        EXPECT_FALSE(CLIArgsParser::Parse(2, argv, args)) << command;
    }
}

TEST(CLIArgsParserTest, Parse_PidOutOfIntRange_ReturnsFalse)
{
    char prog[] = "ubstat";
    char cmd[] = "stat";
    char opt[] = "-p";
    char val[] = "99999999999"; /* > INT32_MAX, 64-bit strtol returns it unclamped by int cast */
    char *argv[] = {prog, cmd, opt, val};
    CLIArgsParser::ParsedArgs args;
    EXPECT_FALSE(CLIArgsParser::Parse(4, argv, args));
}

TEST(CLIArgsParserTest, Parse_NegativePid_ReturnsFalse)
{
    char prog[] = "ubstat";
    char cmd[] = "stat";
    char opt[] = "-p";
    char val[] = "-5";
    char *argv[] = {prog, cmd, opt, val};
    CLIArgsParser::ParsedArgs args;
    EXPECT_FALSE(CLIArgsParser::Parse(4, argv, args));
}

TEST(CLIArgsParserTest, Parse_NonNumericPid_ReturnsFalse)
{
    char prog[] = "ubstat";
    char cmd[] = "stat";
    char opt[] = "-p";
    char val[] = "abc";
    char *argv[] = {prog, cmd, opt, val};
    CLIArgsParser::ParsedArgs args;
    EXPECT_FALSE(CLIArgsParser::Parse(4, argv, args));
}

TEST(CLIArgsParserTest, Parse_TrailingGarbagePid_ReturnsFalse)
{
    char prog[] = "ubstat";
    char cmd[] = "stat";
    char opt[] = "-p";
    char val[] = "123abc";
    char *argv[] = {prog, cmd, opt, val};
    CLIArgsParser::ParsedArgs args;
    EXPECT_FALSE(CLIArgsParser::Parse(4, argv, args));
}

TEST(CLIArgsParserTest, Parse_IntMaxPid_ReturnsTrue)
{
    char prog[] = "ubstat";
    char cmd[] = "stat";
    char opt[] = "-p";
    char val[] = "2147483647";
    char *argv[] = {prog, cmd, opt, val};
    CLIArgsParser::ParsedArgs args;
    EXPECT_TRUE(CLIArgsParser::Parse(4, argv, args));
    EXPECT_EQ(INT_MAX, args.pid);
}

} // namespace

TEST(CLIArgsParserTest, Parse_ZeroPid_ReturnsTrue)
{
    char prog[] = "ubstat";
    char cmd[] = "stat";
    char opt[] = "-p";
    char val[] = "0";
    char *argv[] = {prog, cmd, opt, val};
    CLIArgsParser::ParsedArgs args;
    EXPECT_TRUE(CLIArgsParser::Parse(4, argv, args));
    EXPECT_EQ(0, args.pid);
}

TEST(CLIArgsParserTest, Parse_EmptyPid_ReturnsFalse)
{
    char prog[] = "ubstat";
    char cmd[] = "stat";
    char opt[] = "-p";
    char val[] = "";
    char *argv[] = {prog, cmd, opt, val};
    CLIArgsParser::ParsedArgs args;
    EXPECT_FALSE(CLIArgsParser::Parse(4, argv, args));
}

/* 超出 long 表示范围: strtol 置 errno=ERANGE 并返回 LONG_MAX, 必须拒绝 */
TEST(CLIArgsParserTest, Parse_PidOverflowLong_ReturnsFalse)
{
    char prog[] = "ubstat";
    char cmd[] = "stat";
    char opt[] = "-p";
    char val[] = "99999999999999999999999999";
    char *argv[] = {prog, cmd, opt, val};
    CLIArgsParser::ParsedArgs args;
    EXPECT_FALSE(CLIArgsParser::Parse(4, argv, args));
}

TEST(CLIArgsParserTest, Parse_DelayWithType_ReturnsTrue)
{
    char prog[] = "ubstat";
    char cmd[] = "delay";
    char pidOpt[] = "-p";
    char pidVal[] = "1234";
    char typeOpt[] = "--type";
    char typeVal[] = "query";
    char *argv[] = {prog, cmd, pidOpt, pidVal, typeOpt, typeVal};
    CLIArgsParser::ParsedArgs args;
    ASSERT_TRUE(CLIArgsParser::Parse(6, argv, args));
    EXPECT_EQ(CLICommand::DELAY, args.command);
    EXPECT_EQ(1234, args.pid);
    EXPECT_EQ("query", args.type);
}

TEST(CLIArgsParserTest, Parse_ShortTypeOption_SetsType)
{
    char prog[] = "ubstat";
    char cmd[] = "delay";
    char pidOpt[] = "-p";
    char pidVal[] = "1234";
    char typeOpt[] = "-t";
    char typeVal[] = "enable";
    char *argv[] = {prog, cmd, pidOpt, pidVal, typeOpt, typeVal};
    CLIArgsParser::ParsedArgs args;
    ASSERT_TRUE(CLIArgsParser::Parse(6, argv, args));
    EXPECT_EQ(CLICommand::DELAY, args.command);
    EXPECT_EQ("enable", args.type);
}

TEST(CLIArgsParserTest, Parse_HelpOption_PrintsUsageAndReturnsFalse)
{
    char prog[] = "ubstat";
    char help[] = "--help";
    char *argv[] = {prog, help};
    CLIArgsParser::ParsedArgs args;
    EXPECT_FALSE(CLIArgsParser::Parse(2, argv, args));
}

TEST(CLIArgsParserTest, Parse_MissingCommand_PrintsUsageAndReturnsFalse)
{
    char prog[] = "ubstat";
    char opt[] = "-p";
    char val[] = "1234";
    char *argv[] = {prog, opt, val};
    CLIArgsParser::ParsedArgs args;
    EXPECT_FALSE(CLIArgsParser::Parse(3, argv, args));
}

TEST(CLIArgsParserTest, Parse_InvalidCommand_ReturnsFalse)
{
    char prog[] = "ubstat";
    char opt[] = "-p";
    char val[] = "1234";
    char cmd[] = "foo";
    char *argv[] = {prog, opt, val, cmd};
    CLIArgsParser::ParsedArgs args;
    EXPECT_FALSE(CLIArgsParser::Parse(4, argv, args));
}
