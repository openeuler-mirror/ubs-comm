/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You can obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef UBS_COMM_STAT_EXPORTER_DEFS_H
#define UBS_COMM_STAT_EXPORTER_DEFS_H

#include <cstdint>
#include <string>

namespace ock {
namespace ubs {

struct StatExportConfig {
    std::string export_path;
    uint32_t interval_sec = 10;
    uint32_t copies = 3;
};

}  // namespace ubs
}  // namespace ock

#endif  // UBS_COMM_STAT_EXPORTER_DEFS_H
