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
#include "golden_cmd_connecting.h"
#include "golden_cmd_data.h"
#include "golden_cmd_help.h"
#include "golden_cmd_pingpong.h"
#include "golden_cmd_pingpong_epoll.h"
#include "golden_cmd_show.h"
#include "golden_cmd_version.h"

namespace golden {
void SubCommandRegistry::RegisterAll() noexcept
{
    RegisterSubCommand<SubCommandHelp>(SUB_CMD_MINUS_H);
    RegisterSubCommand<SubCommandVersion>(SUB_CMD_MINUS_V);
    RegisterSubCommand<SubCommandPingpong>(SUB_CMD_PINGPONG);
    RegisterSubCommand<SubCommandPingpongEpoll>(SUB_CMD_PINGPONG_EPOLL);
    RegisterSubCommand<SubCommandData>(SUB_CMD_DATA);
    RegisterSubCommand<SubCommandShow>(SUB_CMD_SHOW);
    RegisterSubCommand<SubCommandConnecting>(SUB_CMD_CONN);
}
} // namespace golden