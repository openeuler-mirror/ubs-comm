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

#ifndef UBS_COMM_STAT_EXPORTER_H
#define UBS_COMM_STAT_EXPORTER_H

#include <string>
#include "stat_exporter_defs.h"

namespace ock {
namespace ubs {

class StatExporter {
public:
    static StatExporter &Instance()
    {
        static StatExporter inst;
        return inst;
    }

    StatExporter() = default;
    ~StatExporter() = default;
    StatExporter(const StatExporter &) = delete;
    StatExporter &operator=(const StatExporter &) = delete;

    void Init(const StatExportConfig &cfg);
    void Finalize();
    bool IsEnabled() const { return m_enabled; }
    void ExportAll();

private:
    void ExportStatsMgr(const std::string &path, uint32_t pid, time_t ts);
    void ExportTxStat(const std::string &path, uint32_t pid, time_t ts);
    void ExportRxStat(const std::string &path, uint32_t pid, time_t ts);
    void RotateFiles(const std::string &dir, uint32_t pid, uint32_t copies);

    bool m_enabled = false;
    StatExportConfig m_cfg;
};

}  // namespace ubs
}  // namespace ock

#endif  // UBS_COMM_STAT_EXPORTER_H
