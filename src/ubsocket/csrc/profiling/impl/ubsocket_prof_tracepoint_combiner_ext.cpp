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
#include "ubsocket_prof_tracepoint_combiner_ext.h"

#include <cstring>

namespace ock {
namespace ubs {
namespace profiling {
constexpr int COL_WIDTH_MIN_EXT = 20;
constexpr int COL_WIDTH_MAX_EXT = 45;

void WriteTracePointTitleExt(std::ostringstream &oss)
{
    oss << std::left << std::setw(COL_WIDTH_MAX_EXT) << "[TRACE_NAME]" << std::setw(COL_WIDTH_MIN_EXT) << "SUCCESS"
        << std::setw(COL_WIDTH_MIN_EXT) << "FAILURE" << std::setw(COL_WIDTH_MIN_EXT) << "TOTAL(ns)"
        << std::setw(COL_WIDTH_MIN_EXT) << "AVG(ns)" << std::setw(COL_WIDTH_MIN_EXT) << "MAX(ns)"
        << std::setw(COL_WIDTH_MIN_EXT) << "MIN(ns)" << std::setw(COL_WIDTH_MIN_EXT) << "P99(ns)"
        << std::setw(COL_WIDTH_MIN_EXT) << "P9999(ns)" << "\n";
}

void TraceCombinerExt::OutputTraceGroupExt(std::ostringstream &oss, const TraceGroupExtPtr &allTraceGroup)
{
    for (size_t i = 0; i < allTraceGroup->points_.size(); i++) {
        OutputTracePointStatsExt(oss, allTraceGroup->points_[i]);
    }
}

int TraceCombinerExt::OutputTraceGroupCliExt(char **out_buf, const TraceGroupExtPtr &allTraceGroup)
{
    std::ostringstream oss;
    OutputTraceGroupExt(oss, allTraceGroup);
    std::string outStr = oss.str();
    if (outStr.empty()) {
        return -1;
    }
    /* 连同结尾 NUL 一次性拷贝：避免单独写 buf[dataLen]，且 dataLen 上界受
     * outStr.size() 约束，GCC 不再误判 malloc(size+1) 后写越界。 */
    char *buf = static_cast<char *>(malloc(outStr.size() + 1));
    if (buf == nullptr) {
        return -1;
    }
    memcpy(buf, outStr.c_str(), outStr.size() + 1);
    *out_buf = buf;
    return static_cast<int>(outStr.size());
}

void TraceCombinerExt::OutputTracePointCliExt(std::ostringstream &oss, const TracepointExt &totalTracePoint)
{
    OutputTracePointStatsExt(oss, totalTracePoint);
}

void TraceCombinerExt::OutputTracePointStatsExt(std::ostringstream &oss, const TracepointExt &totalTracePoint)
{
    if (totalTracePoint.has_name == 0) {
        return;
    }
    uint64_t avgTime = totalTracePoint.data.success_count > 0 ?
                           totalTracePoint.data.total_time / totalTracePoint.data.success_count :
                           0;

    uint64_t maxTime = totalTracePoint.data.max_time;
    uint64_t minTime = totalTracePoint.data.min_time;
    // 防御性处理：如果没有成功样本，min_time保持UINT64_MAX，需要转换为0
    if (minTime == UINT64_MAX) {
        minTime = 0;
        maxTime = 0;
    }

    std::string traceName = std::string("[") + totalTracePoint.GetNameExt() + "]";
    oss << std::left << std::setw(COL_WIDTH_MAX_EXT) << traceName << std::setw(COL_WIDTH_MIN_EXT)
        << totalTracePoint.data.success_count << std::setw(COL_WIDTH_MIN_EXT) << totalTracePoint.data.failure_count
        << std::setw(COL_WIDTH_MIN_EXT) << totalTracePoint.data.total_time << std::setw(COL_WIDTH_MIN_EXT) << avgTime
        << std::setw(COL_WIDTH_MIN_EXT) << maxTime << std::setw(COL_WIDTH_MIN_EXT)
        << minTime << std::setw(COL_WIDTH_MIN_EXT) << totalTracePoint.data.pp99_time
        << std::setw(COL_WIDTH_MIN_EXT) << totalTracePoint.data.pp9999_time << "\n";
}
} // namespace profiling
} // namespace ubs
} // namespace ock
