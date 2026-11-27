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
#ifndef UBS_COMM_RAW_SOCKET_H
#define UBS_COMM_RAW_SOCKET_H

#include "core/ubsocket_socket.h"

namespace ock {
namespace ubs {
class RawSocket : public SocketBase {
public:
    explicit RawSocket(int fd) noexcept : SocketBase(fd, SocketProtocol::TCP){}
    ~RawSocket() override {}

    static Result SetRawSocket(int new_fd, SocketCreateType type)
    {
        SocketPtr socketPtr;
        Result ret = SocketBase::Create(new_fd, SocketProtocol::TCP, socketPtr);
        if (ret != UBS_OK) {
            UBS_VLOG_ERR("Create raw socketFd failed, fd: %d, ret: %d\n", new_fd, ret);
            return ret;
        }
        socketPtr->create_type_ = type;
        ArraySet<Socket>::GetInstance().OverrideItem(new_fd, socketPtr.Get());
        return UBS_OK;
    }

    ALWAYS_INLINE int Accept(const SocketPtr &sock, struct sockaddr *address, socklen_t *address_len) override
    {
        int fd = LibcApi::accept(sock->Fd(), address, address_len);
        if (fd < 0) {
            return fd;
        }
        if (SetRawSocket(fd, SOCK_CREATE_TYPE_ACCEPT) != UBS_OK) {
            LibcApi::close(fd);
            return -1;
        }
        return fd;
    }

    ALWAYS_INLINE int Connect(SocketPtr &sock, const struct sockaddr *address, socklen_t address_len) override
    {
        return LibcApi::connect(sock->Fd(), address, address_len);
    }

    ALWAYS_INLINE ssize_t WriteV(const SocketPtr &sock, const struct iovec *iov, int iovcnt) override
    {
        return LibcApi::writev(sock->Fd(), iov, iovcnt);
    }

    ALWAYS_INLINE ssize_t ReadV(const SocketPtr &sock, const struct iovec *iov, int iovcnt) override
    {
        return LibcApi::readv(sock->Fd(), iov, iovcnt);
    }

    ALWAYS_INLINE ssize_t Send(const SocketPtr &sock, const void *buf, size_t len, int flags) override
    {
        return LibcApi::send(sock->Fd(), buf, len, flags);
    }

    ALWAYS_INLINE ssize_t Recv(const SocketPtr &sock, void *buf, size_t len, int flags) override
    {
        return LibcApi::recv(sock->Fd(), buf, len, flags);
    }

    ALWAYS_INLINE int GetSockOpt(int fd, int level, int optname, void *optval, socklen_t *optlen) override
    {
        if (level == static_cast<int>(UbsocketLevel::SOL_UB) &&
            optname == static_cast<int>(UbSocketOpt::UBS_OPT_PROTOCOL)) {
            return SocketBase::GetSockOpt(fd, level, optname, optval, optlen);
        }
        return LibcApi::getsockopt(fd, level, optname, optval, optlen);
    }

private:
    Result Initialize() noexcept override
    {
        return UBS_OK;
    }

    void UnInitialize() noexcept override {}

    bool IsBindRemote() override
    {
        return false;
    }
};

using RawSocketPtr = Ref<RawSocket>;

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_RAW_SOCKET_H
