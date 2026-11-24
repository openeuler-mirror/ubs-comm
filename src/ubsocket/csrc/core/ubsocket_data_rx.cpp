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

#include "ubsocket_data_rx.h"

#include "common/ubsocket_common_includes.h"
#include "ubsocket_socket.h"

namespace ock {
namespace ubs {
DataRx::DataRx(const SocketPtr &sock, DataRxOps *ops) : fd_(sock->raw_socket_), event_fd_(sock->event_fd_), rx_ops_(ops)
{
    /* caller must make sure ops is not null */
}

DataRx::~DataRx()
{
    delete rx_ops_;
    rx_ops_ = nullptr;
}

DataRx::DataRx(DataRx &&other) noexcept : fd_(other.fd_), event_fd_(other.event_fd_), rx_ops_(other.rx_ops_)
{
    other.rx_ops_ = nullptr;
}

DataRx &DataRx::operator=(DataRx &&other) noexcept
{
    if (this != &other) {
        delete rx_ops_;
        fd_ = other.fd_;
        event_fd_ = other.event_fd_;
        rx_ops_ = other.rx_ops_;
        other.rx_ops_ = nullptr;
    }
    return *this;
}

ssize_t DataRx::ReadV(const SocketPtr &sock, const struct iovec *iov, int iovcnt, uint32_t flags)
{
    if (UNLIKELY(iov == nullptr || iovcnt == 0)) {
        errno = EINVAL;
        UBS_VLOG_WARN("ReadV invalid argument, fd: %d, ret: %d, errno: %d, errmsg: %s\n", fd_, -1, errno,
                      Func::Error2Str(errno));
        return -1;
    }

    UBS_VLOG_TRACE("enter DataRx::ReadV fd=%d, iovcnt=%d, iov[0].buf=%p", sock->Fd(), iovcnt, iov[0].iov_base);

    if (sock->State() == SOCK_STAT_BROKEN) {
        errno = EPIPE;
        UBS_VLOG_TRACE("socket(%d) is broken for physical link error.", sock->Fd());
        return -1;
    }

    for (int i = 0; i < iovcnt; i++) {
        if (UNLIKELY(iov[i].iov_base == nullptr)) {
            errno = EINVAL;
            UBS_VLOG_WARN("ReadV invalid argument, fd: %d, ret: %d, errno: %d, errmsg: %s\n", fd_, -1, errno,
                          Func::Error2Str(errno));
            return -1;
        }
    }

    if (UNLIKELY(rx_ops_ == nullptr)) {
        errno = ENOTCONN;
        UBS_VLOG_ERR("socket(%d) rx ops null", sock->Fd());
        return -1;
    }

    return rx_ops_->ReadV(sock, iov, iovcnt, flags);
}
} // namespace ubs
} // namespace ock
