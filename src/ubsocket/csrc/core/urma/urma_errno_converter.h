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
#ifndef UBS_COMM_URMA_ERRNO_CONVERTER_H
#define UBS_COMM_URMA_ERRNO_CONVERTER_H

#include <cerrno>

#include "common/ubsocket_defines.h"
#include "under_api/urma/urma_opcode.h"
#include "under_api/urma/urma_types.h"

namespace ock {
namespace ubs {
namespace urma {

/**
 * Urma API group, used only to pick the fallback errno when the underlying API
 * returns no usable error info (`URMA_FAIL` / 0 / negative).
 *
 * Grouping follows the interface responsibility taxonomy in the INVENTORY doc
 * (not a POSIX-legal value set); fallbacks converge to two values:
 * lifecycle & device discovery -> `ENODEV` (device/driver unavailable),
 * everything else -> `EIO` (driver-level operation failure).
 *
 * | Group           | Functions                                                       | Fallback errno |
 * |-----------------|-----------------------------------------------------------------|----------------|
 * | UAG_LIFECYCLE   | urma_init / urma_uninit / register_log_func                     | ENODEV         |
 * | UAG_DEVICE      | urma_get_device_list / urma_get_device_by_name / urma_get_eid_list / urma_query_device | ENODEV |
 * | UAG_CONTEXT     | urma_create_context                                             | EIO            |
 * | UAG_RESOURCE    | urma_create_jfce / urma_create_jfc / urma_create_jfs / urma_create_jfr / urma_create_jetty / urma_import_jetty / urma_bind_jetty / urma_register_seg / urma_unregister_seg / urma_import_seg | EIO |
 * | UAG_DATA_PATH   | urma_post_jetty_send_wr / urma_post_jetty_recv_wr               | EIO            |
 * | UAG_COMPLETION  | urma_poll_jfc / urma_wait_jfc / urma_rearm_jfc                  | EIO            |
 */
enum class UrmaApiGroup : uint8_t
{
    UAG_LIFECYCLE = 0,
    UAG_DEVICE,
    UAG_CONTEXT,
    UAG_RESOURCE,
    UAG_DATA_PATH,
    UAG_COMPLETION,
    UAG_COUNT
};

/**
 * urma return value -> POSIX errno converter (pure, stateless, header-only).
 *
 * Core fact: `urma_opcode.h` explicitly aliases each `URMA_E*` to the same-named
 * Linux errno (`URMA_EAGAIN=EAGAIN`, `URMA_EINVAL=EINVAL`, ...), so a concrete
 * error code can pass through unchanged without a per-interface lookup table.
 * Fallback by `UrmaApiGroup` applies only when there is NO valid error info.
 *
 * The three entry points match the three input sources (`urma_status_t` is
 * `typedef int`; status and errno share the same numeric domain but "0" means
 * different things, hence distinct names instead of overloads):
 * - `Convert(urma_status_t, group)`: status-returning interfaces, 0 == success
 * - `ConvertErrno(int, group)`: errno captured after a pointer API returned NULL
 *   (or an int API returned -1), 0 == driver left it unset
 * - `ConvertCrStatus(urma_cr_status_t)`: CR completion status (separate enum
 *   domain, faithful table lookup)
 */
class UrmaErrnoConverter {
public:
    /**
     * @brief Convert the return value of a status-returning urma API. May be
     *        called on both the success and failure paths.
     *
     * Each known `urma_status_t` is mapped explicitly (for review convenience):
     * - `URMA_SUCCESS` -> 0
     * - `URMA_EAGAIN` / `URMA_ENOMEM` / `URMA_ENOPERM` / `URMA_ETIMEOUT` /
     *   `URMA_EINVAL` / `URMA_EEXIST` / `URMA_EINPROGRESS` -> same-named errno
     *   (identical numeric value)
     * - `URMA_FAIL` (0x1000, not an errno sentinel) / unknown / negative ->
     *   fallback by `UrmaApiGroup`
     *
     * @param status return value of the urma API
     * @param group  urma API group, statically decided at the call site, used
     *               for fallback only when no explicit error code exists
     * @return target POSIX errno (positive); 0 on success
     */
    static int Convert(urma_status_t status, UrmaApiGroup group);

    /**
     * @brief Convert the errno captured immediately after a pointer-returning
     *        API returned NULL (or an int-returning API returned -1).
     *        Call on the FAILURE path only; the input is errno, not
     *        `urma_status_t`.
     *
     * On such failures the driver may or may not have set errno. Call-site
     * contract: reset `errno = 0` before the call, then pass the captured errno.
     * - `> 0` (legitimate errno set by the driver) -> pass through unchanged
     * - `0` (driver left it unset) / negative -> fallback by `UrmaApiGroup`
     *
     * Note: `URMA_FAIL` (0x1000) is a status-domain sentinel and is only handled
     * by `Convert(urma_status_t, ...)`; it never reaches this function in
     * normal semantics (errno is never 0x1000).
     *
     * @param cur_errno errno captured right after the call
     * @param group     urma API group, statically decided at the call site
     * @return target POSIX errno (positive)
     */
    static int ConvertErrno(int cur_errno, UrmaApiGroup group);

    /**
     * @brief Convert a CR completion status (`urma_cr_status_t`) to a POSIX errno.
     *
     * CR status is a separate enum domain (0..16) whose numeric values collide
     * with errno (e.g. `URMA_CR_LOC_LEN_ERR=2` is exactly `ENOENT`), so it must
     * NOT pass through; a faithful table lookup is required. Currently NOT wired
     * into production (zero call sites, UT coverage only); it will be plugged in
     * when the poller thread `UrmaBackend::HandleErrorCqe` needs to report errno
     * to the user.
     *
     * @param cr_status completion record status
     * @return 0 or the target errno (unlisted statuses fall back to `EIO`)
     */
    static int ConvertCrStatus(urma_cr_status_t cr_status);

private:
    /* Unified fallback when no valid error info: lifecycle/device discovery -> ENODEV, others -> EIO */
    static int Fallback(UrmaApiGroup group);
};

ALWAYS_INLINE int UrmaErrnoConverter::Convert(urma_status_t status, UrmaApiGroup group)
{
    switch (status) {
        case URMA_SUCCESS:
            return 0;

        case URMA_EAGAIN:
            return EAGAIN;

        case URMA_ENOMEM:
            return ENOMEM;

        case URMA_ENOPERM:
            return EPERM;

        case URMA_ETIMEOUT:
            return ETIMEDOUT;

        case URMA_EINVAL:
            return EINVAL;

        case URMA_EEXIST:
            return EEXIST;

        case URMA_EINPROGRESS:
            return EINPROGRESS;

        case URMA_FAIL:
        default:
            return Fallback(group); // URMA_FAIL (non-errno sentinel) / unknown / negative -> fallback by group
    }
}

ALWAYS_INLINE int UrmaErrnoConverter::ConvertErrno(int cur_errno, UrmaApiGroup group)
{
    if (cur_errno > 0) {
        return cur_errno; // driver set a valid errno, pass through
    }
    return Fallback(group); // 0 (driver left it unset) or negative
}

ALWAYS_INLINE int UrmaErrnoConverter::Fallback(UrmaApiGroup group)
{
    if (group == UrmaApiGroup::UAG_LIFECYCLE || group == UrmaApiGroup::UAG_DEVICE) {
        return ENODEV;
    }
    return EIO;
}

ALWAYS_INLINE int UrmaErrnoConverter::ConvertCrStatus(urma_cr_status_t cr_status)
{
    switch (cr_status) {
        case URMA_CR_SUCCESS:
            return 0;

        case URMA_CR_RNR_RETRY_CNT_EXC_ERR:
            return EAGAIN;

        case URMA_CR_ACK_TIMEOUT_ERR:
            return ETIMEDOUT;

        case URMA_CR_LOC_ACCESS_ERR:
        case URMA_CR_REM_ACCESS_ABORT_ERR:
            return EACCES;

        case URMA_CR_LOC_LEN_ERR:
        case URMA_CR_REM_RESP_LEN_ERR:
            return EMSGSIZE;

        case URMA_CR_LOC_OPERATION_ERR:
        case URMA_CR_REM_OPERATION_ERR:
            return EIO;

        case URMA_CR_WR_FLUSH_ERR:
        case URMA_CR_WR_FLUSH_ERR_DONE:
            return ENETRESET;

        case URMA_CR_LOC_DATA_POISON:
        case URMA_CR_REM_DATA_POISON:
            return EIO;

        default:
            break;
    }

    return EIO;
}

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_ERRNO_CONVERTER_H
