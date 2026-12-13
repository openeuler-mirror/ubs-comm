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

#ifndef UBS_COMM_STAT_COLLECTOR_H
#define UBS_COMM_STAT_COLLECTOR_H

#include <string>

#include "cli_message_buffer.h"

namespace ock {
namespace ubs {

bool CollectStat(CLIMessageBuffer &message);
int CollectIobuf(std::string &text);
int CollectJettyPoolStat(std::string &text);

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_STAT_COLLECTOR_H
