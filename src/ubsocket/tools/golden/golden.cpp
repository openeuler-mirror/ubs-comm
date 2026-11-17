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
#include "golden_cmd.h"

int main(int argc, char *argv[])
{
    using namespace golden;

    /* initial all sub commands */
    SubCommandRegistry::Instance().RegisterAll();

    /* parse cmd str */
    CmdParser parser(argc, argv);

    /* create the sub command by name, fallback to help if not registered */
    auto sub_cmd_name = parser.SubCmd();
    auto sub_cmd = SubCommandRegistry::Instance().Create(sub_cmd_name, parser.Params());
    if (sub_cmd == nullptr) {
        std::cout << "Invalid sub command\n" << std::endl;
        sub_cmd = SubCommandRegistry::Instance().Create(SUB_CMD_MINUS_H, parser.Params());
    }

    /* set ubsocket logger level */
    auto log_level = getenv("GOLDEN_LOG_LEVEL");
    if (log_level != nullptr) {
        ubsocket_set_log_level(atoi(log_level));
        Log::Instance().set_log_level(atoi(log_level));
    } else {
        ubsocket_set_log_level(3);
        Log::Instance().set_log_level(3);
    }

    /* execute sub command; ubsocket resource release is handled uniformly by the SubCommand lifecycle */
    return sub_cmd->Execute();
}
