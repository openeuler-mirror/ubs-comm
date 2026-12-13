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
#include "urma_time_page.h"

#include <sys/mman.h>

#include <cstring>

#include "urma_setting.h"
#include "urma_wrapper.h"

namespace ock {
namespace ubs {
namespace urma {

Result UrmaTimePage::Init(const UrmaContextPoolPtr &ctxPool) noexcept
{
    if (enabled_) {
        return UBS_OK;
    }
    if (UNLIKELY(ctxPool == nullptr)) {
        UBS_SLOG_ERR("The time page cannot be initialized without a context pool, so cross-process time sharing is "
                     "disabled; verify backend init order.");
        return UBS_ERROR;
    }

    void *page = mmap(nullptr, kPageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (UNLIKELY(page == MAP_FAILED)) {
        UBS_SLOG_ERR("mmap of the 4K time page failed, so cross-process time sharing is disabled; check memory and "
                     "address-space limits. ( errno="
                     << errno << " )");
        return UBS_ERROR;
    }
    page_ = page;
    base_ = reinterpret_cast<uintptr_t>(page);
    std::memset(page, 0, kPageSize);

    ResetSlots();

    auto contexts = ctxPool->Contexts();
    for (auto &iter : contexts) {
        const auto &ctx = iter.second;
        if (ctx == nullptr) {
            continue;
        }

        urma_reg_seg_flag_t flag{};
        flag.value = 0;
        flag.bs.token_policy = URMA_TOKEN_NONE;
        flag.bs.cacheable = URMA_NON_CACHEABLE;
        flag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE | URMA_ACCESS_ATOMIC;

        urma_seg_cfg_t segCfg = {.va = base_,
                                 .len = kPageSize,
                                 .token_id = nullptr,
                                 .token_value = {},
                                 .flag = flag,
                                 .user_ctx = 0,
                                 .iova = 0};
        segCfg.token_id = ctx->TokenId();
        segCfg.flag.bs.token_id_valid = (segCfg.token_id != nullptr) ? URMA_TOKEN_ID_VALID : URMA_TOKEN_ID_INVALID;
        errno = 0;
        auto seg = UrmaApi::urma_register_seg(ctx->Handle(), &segCfg);
        if (UNLIKELY(seg == nullptr)) {
            errno = UrmaErrnoConverter::ConvertErrno(errno, UrmaApiGroup::UAG_RESOURCE);
            UBS_SLOG_ERR("Registering the 4K time page failed, so cross-process time sharing is disabled; clients fall "
                         "back to the unsupported error. ( ctx="
                         << ctx->Id() << ", errno=" << errno << " )");
            UnInit();
            return UBS_ERROR;
        }
        segs_[ctx->Id()] = seg;
    }

    if (UNLIKELY(segs_.empty())) {
        UBS_SLOG_ERR(
            "The time page registered on no URMA context, so cross-process time sharing is disabled; check the "
            "context pool.");
        UnInit();
        return UBS_ERROR;
    }

    enabled_ = true;
    UBS_VLOG_INFO("URMA time page initialized (base=0x%lx, contexts=%zu, refresh_us=%u)",
                  static_cast<unsigned long>(base_), segs_.size(), UrmaSetting::UBS_TIME_PAGE_REFRESH_US);
    return UBS_OK;
}

void UrmaTimePage::UnInit() noexcept
{
    for (auto &item : segs_) {
        if (item.second == nullptr) {
            continue;
        }
        auto ret = UrmaApi::urma_unregister_seg(item.second);
        if (UNLIKELY(ret != URMA_SUCCESS)) {
            UBS_VLOG_WARN(
                "[URMA_API] Failed to unregister the time page segment, continuing teardown. ( ctx=%u, ret=%d )",
                item.first, ret);
        }
    }
    segs_.clear();

    if (page_ != nullptr) {
        (void)munmap(page_, kPageSize);
        page_ = nullptr;
    }
    base_ = 0;
    enabled_ = false;
}

int UrmaTimePage::AllocSlot() noexcept
{
    if (UNLIKELY(!enabled_)) {
        return -1;
    }
    for (uint32_t word = 0; word < kSlotWords; ++word) {
        uint64_t cur = slots_[word].load(std::memory_order_acquire);
        for (;;) {
            uint64_t avail = ~cur;
            if (word == 0) {
                avail &= ~1ULL; /* slot 0 is the published clock and never allocatable */
            }
            if (avail == 0) {
                break;
            }
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(avail));
            const uint64_t next = cur | (1ULL << bit);
            if (slots_[word].compare_exchange_weak(cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return static_cast<int>(word * 64U + bit);
            }
            /* cur is refreshed on failure; retry this word. */
        }
    }
    return -1;
}

} // namespace urma
} // namespace ubs
} // namespace ock
