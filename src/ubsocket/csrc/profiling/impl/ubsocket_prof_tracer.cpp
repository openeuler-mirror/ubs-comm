/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-hcom is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include "ubsocket_prof_tracer.h"
#include "ubsocket_prof_tracepoint_dumper.h"

namespace ock {
namespace ubs {
namespace profiling {
thread_local TraceGroup *Tracer::tls_group = nullptr;

Result Tracer::Init(const TracerOptions &options) noexcept
{
    std::lock_guard<std::mutex> guard(mutex_);
    if (inited_) {
        UBS_VLOG_DEBUG("Already initialized");
        return UBS_OK;
    }

    if (options.tracepoint_count > 1000L) {
        UBS_VLOG_ERR("Invalid options, tracepoint count %d is too large", options.tracepoint_count);
        return UBS_INVALID_PARAM;
    }

    /* for 1024 threads */
    trace_groups_.reserve(1024L);

    /* create traceCombiner */
    trace_combiner_ = MakeRef<TraceCombiner>();
    if (trace_combiner_ == nullptr) {
        UBS_VLOG_ERR("Create trace combiner failed, probably out of memory");
        return UBS_ERROR;
    }

    /* create dump thread if enabled */
    if (options.enable_dump) {
        dump_thread_ = MakeRef<DumpThread>();
        if (dump_thread_ == nullptr) {
            UBS_VLOG_ERR("Create trace dump thread failed, probably out of memory");
            return UBS_ERROR;
        }
        dump_thread_->DumpStart(options.dump_path, options.dump_interval_min);
    }

    options_ = options;
    inited_ = true;
    UBS_VLOG_DEBUG("Ubsocket tracer init success.");
    return UBS_OK;
}

void Tracer::UnInit() noexcept
{
    DumpThreadPtr dump_thread;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!inited_) {
            UBS_VLOG_DEBUG("Tracer not initialized");
            return;
        }
        // Move the dump thread out under the lock, but do not stop it here.
        // The dumper thread performs its final DumpData() -> Combine() before
        // exiting, and Combine() locks mutex_ itself.
        dump_thread = std::move(dump_thread_);
    }

    if (dump_thread != nullptr) {
        dump_thread->DumpStop();
    }

    {
        std::lock_guard<std::mutex> guard(mutex_);
        inited_ = false;
    }
    UBS_VLOG_DEBUG("Ubsocket tracer uninit success.");
}

Result Tracer::CreateTraceGroup() noexcept
{
    if (tls_group != nullptr) {
        return UBS_OK;
    }

    /* create and init group without mutex */
    auto group = MakeRef<TraceGroup>(options_.tracepoint_count);
    if (group == nullptr) {
        UBS_VLOG_ERR("Create trace group failed, probably out of memory");
        return UBS_ERROR;
    }

    auto result = group->Init();
    if (result != UBS_OK) {
        UBS_VLOG_ERR("Init trace group failed, probably out of memory");
        return UBS_ERROR;
    }

    /* add to vector after held mutex */
    std::lock_guard<std::mutex> guard(mutex_);
    if (!inited_) {
        UBS_VLOG_ERR("Tracer has not been initialize");
        return UBS_ERROR;
    }

    trace_groups_.push_back(group);

    /* increase ref and assign to tls */
    group->IncreaseRef();
    tls_group = group.Get();
    return UBS_OK;
}

int Tracer::Combine(TraceGroupPtr &out) noexcept
{
    out = MakeRef<TraceGroup>(options_.tracepoint_count);
    if (out == nullptr) {
        return -1;
    }

    if (out->Init() != 0) {
        return -1;
    }

    std::vector<TraceGroupPtr> localTraceGroup;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!inited_) {
            UBS_VLOG_ERR("Tracer has not been initialize");
            return UBS_ERROR;
        }
        localTraceGroup = trace_groups_;
    }

    for (uint32_t i = 0; i < options_.tracepoint_count; i++) {
        auto &combined_tp = out->points_[i];
        for (auto &thread : localTraceGroup) {
            if (trace_combiner_->CombinerTracePoint(combined_tp, thread->points_[i]) != UBS_OK) {
                UBS_VLOG_ERR("Error to trace combiner data");
                return UBS_ERROR;
            }
        }
    }

    return 0;
}

/*
 * combine data and stream to oss
 */
int Tracer::Combine(std::ostringstream &oss) noexcept
{
    TraceGroupPtr out;
    int ret = Combine(out);
    if (ret == UBS_OK) {
        trace_combiner_->OutputTraceGroup(oss, out);
    }

    return ret;
}

/*
 * combine data and output char *
 * reurn out_buf len
 */
int Tracer::Combine(char **out_buf) noexcept
{
    TraceGroupPtr out;
    int ret = Combine(out);
    if (ret == UBS_OK) {
        ret = trace_combiner_->OutputTraceGroupCli(out_buf, out);
    }

    return ret;
}

void Tracer::Reset() noexcept
{
    std::lock_guard<std::mutex> guard(mutex_);
    for (auto &thread : trace_groups_) {
        thread->Reset();
    }
}

} // namespace profiling
} // namespace ubs
} // namespace ock