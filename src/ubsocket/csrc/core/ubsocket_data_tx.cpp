/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include "ubsocket_data_tx.h"

#include "profiling/ubsocket_prof.h"
#include "under_api/dl_libc_api.h"

#include "ubsocket_socket.h"

namespace ock {
namespace ubs {

DataTx::DataTx(const SocketPtr &sock, DataTxOps *ops) : fd_(sock->raw_socket_), event_fd_(sock->event_fd_), tx_ops_(ops)
{
    /* caller must make sure ops is not null */
}

DataTx::~DataTx()
{
    delete tx_ops_;
    tx_ops_ = nullptr;
}

DataTx::DataTx(DataTx &&other) noexcept : fd_(other.fd_), event_fd_(other.event_fd_), tx_ops_(other.tx_ops_)
{
    other.tx_ops_ = nullptr;
}

DataTx &DataTx::operator=(DataTx &&other) noexcept
{
    if (this != &other) {
        delete tx_ops_;
        fd_ = other.fd_;
        event_fd_ = other.event_fd_;
        tx_ops_ = other.tx_ops_;
        other.tx_ops_ = nullptr;
    }
    return *this;
}

ssize_t DataTx::WriteV(const SocketPtr &sock, const struct iovec *iov, int iovcnt, uint32_t flags) noexcept
{
    PROF_START(CORE_WRITE);

    if (sock->State() == SOCK_STAT_BROKEN) {
        errno = EPIPE;
        UBS_VLOG_TRACE("socket(%d) is broken for physical link error.", sock->Fd());
        return -1;
    }

    if (UNLIKELY(iov == nullptr || iovcnt == 0)) {
        errno = EINVAL;
        UBS_SLOG_ERR("WriteV rejected invalid arguments and returns -1/EINVAL; fix the iovec list before retrying. ( "
                     << sock->LogInfo() << ", errno=" << errno << ", errmsg=" << Func::Error2Str(errno) << " )");
        PROF_END(CORE_WRITE, false);
        return -1;
    }

    if (UNLIKELY(sock->State() == SOCK_STAT_CLOSE)) {
        errno = EPIPE;
        UBS_SLOG_ERR("WriteV saw a closed socket and returns -1/EPIPE; stop writing on this fd. ( "
                     << sock->LogInfo() << ", errno=" << errno << ", errmsg=" << Func::Error2Str(errno) << " )");
        PROF_END(CORE_WRITE, false);
        return -1;
    }

    ssize_t result;
    if (UNLIKELY(tx_ops_ == nullptr)) {
        errno = ENOTCONN;
        UBS_SLOG_ERR("WriteV found no tx ops, so the call returns -1/ENOTCONN; finish connection setup before writing. ( "
                     << sock->LogInfo() << " )");
        result = -1;
    } else {
        result = tx_ops_->WriteV(sock, iov, iovcnt, flags);
    }
    PROF_END(CORE_WRITE, result >= 0);
    TRACE_TRY_SWAP(trace);
    return result;
}
} // namespace ubs
} // namespace ock
