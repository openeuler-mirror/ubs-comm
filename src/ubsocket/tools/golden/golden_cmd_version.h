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
#ifndef UBS_COMM_GOLDEN_CMD_VERSION_H
#define UBS_COMM_GOLDEN_CMD_VERSION_H

#include "common/ubsocket_version.h"
#include "golden_cmd.h"

namespace golden {
class SubCommandVersion : public SubCommand {
public:
    SubCommandVersion(const std::string &name, const ParamMap &params) : SubCommand(name, params) {}

protected:
    void SetRules() noexcept override {}

    int DoPrintHelp() noexcept override
    {
        return 0;
    }

    int DoParamByRule() noexcept override
    {
        return 0;
    }

    int DoInitialize() noexcept override
    {
        return 0;
    }

    int DoExecute() noexcept override
    {
        const std::string library_prefix = "library ";
        // The full version string is exported by libubsocket (ock::ubs::BuildVersionFull), so
        // golden's own TU needs none of the build-system commit/time macros.
        std::string version = ock::ubs::BuildVersionFull();
        if (version.compare(0, library_prefix.size(), library_prefix) == 0) {
            version.erase(0, library_prefix.size());
        }

        std::cout << version << std::endl;
        return 0;
    }
};
} // namespace golden

#endif // UBS_COMM_GOLDEN_CMD_VERSION_H
