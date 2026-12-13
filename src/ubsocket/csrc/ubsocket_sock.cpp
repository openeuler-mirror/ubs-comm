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
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <cstdarg>
#include <cstring>
#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_fd_table.h"
#include "common/ubsocket_logger.h"
#include "core/ubsocket_conn_reactor.h"
#include "core/ubsocket_data_tx.h"
#include "core/ubsocket_raw_socket.h"
#include "core/ubsocket_socket.h"
#include "core/ubsocket_socket_helper.h"
#include "include/ubsocket.h"

using namespace ock::ubs;

/* deferred zero-intrusion auto-init (defined in ubsocket.cpp): arms the lazy ubsocket_init on the first
 * intercepted call. */
void UbsocketEnsureAutoInit() noexcept;

/* LD_PRELOAD 符号别名：以「未版本化」的 POSIX 原名导出 ubsocket_* 实现。
   未版本化定义可匹配 glibc 的版本化引用（如 socket@GLIBC_2.2.5），从而完成 LD_PRELOAD 劫持。
   不能用 .symver 打自定义版本（如 LIBUBSOCKET_1.0）：版本名与 glibc 不一致会静默回落到 libc。 */
extern "C" {
int socket(int domain, int type, int protocol) __attribute__((alias("ubsocket_socket"), visibility("default")));
int listen(int fd, int backlog) __attribute__((alias("ubsocket_listen"), visibility("default")));
int connect(int fd, const struct sockaddr *address, socklen_t address_len)
    __attribute__((alias("ubsocket_connect"), visibility("default")));
int close(int fd) __attribute__((alias("ubsocket_close"), visibility("default")));
int accept(int fd, struct sockaddr *address, socklen_t *address_len)
    __attribute__((alias("ubsocket_accept"), visibility("default")));
int accept4(int fd, struct sockaddr *address, socklen_t *address_len, int flags)
    __attribute__((alias("ubsocket_accept4"), visibility("default")));
int getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen)
    __attribute__((alias("ubsocket_getsockopt"), visibility("default")));
ssize_t writev(int fd, const struct iovec *iov, int iovcnt)
    __attribute__((alias("ubsocket_writev"), visibility("default")));
ssize_t readv(int fd, const struct iovec *iov, int iovcnt)
    __attribute__((alias("ubsocket_readv"), visibility("default")));
ssize_t send(int fd, const void *buf, size_t len, int flags)
    __attribute__((alias("ubsocket_send"), visibility("default")));
ssize_t recv(int fd, void *buf, size_t len, int flags)
    __attribute__((alias("ubsocket_recv"), visibility("default")));
ssize_t sendmsg(int fd, const struct msghdr *msg, int flags)
    __attribute__((alias("ubsocket_sendmsg"), visibility("default")));
ssize_t recvmsg(int fd, struct msghdr *msg, int flags)
    __attribute__((alias("ubsocket_recvmsg"), visibility("default")));
int shutdown(int fd, int how) __attribute__((alias("ubsocket_shutdown"), visibility("default")));
int setsockopt(int fd, int level, int optname, const void *optval, socklen_t optlen)
    __attribute__((alias("ubsocket_setsockopt"), visibility("default")));
int getsockname(int fd, struct sockaddr *name, socklen_t *namelen)
    __attribute__((alias("ubsocket_getsockname"), visibility("default")));
int getpeername(int fd, struct sockaddr *name, socklen_t *namelen)
    __attribute__((alias("ubsocket_getpeername"), visibility("default")));
}

UBS_API int UB_API_WRAP(socket)(int domain, int type, int protocol)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::socket(domain, type, protocol);
    }
    int fd;
    bool useUb = domain == AF_SMC;
    UBS_VLOG_DEBUG("socket() domain=%d AF_SMC=%d, protocol=%s", domain, AF_SMC, useUb ? "URMA" : "TCP");
    domain = useUb ? AF_INET : domain;
    fd = LibcApi::socket(domain, type, protocol);
    if (fd < 0) {
        UBS_VLOG_ERR("socket() failed, ret: %d, errno: %d, errmsg: %s\n", fd, errno, Func::Error2Str(errno));
        return fd;
    }
    if (UNLIKELY(static_cast<uint32_t>(fd) >= FD_CAPACITY_HARD_LIMIT)) {
        LibcApi::close(fd);
        errno = EMFILE;
        return -1;
    }
    SocketPtr socketPtr;
    SocketProtocol socketType = useUb ? SocketProtocol::URMA : SocketProtocol::TCP;
    Result ret = SocketBase::Create(fd, socketType, socketPtr);
    if (ret != UBS_OK) {
        UBS_VLOG_ERR("CreateSocketFd() failed, fd: %d, ret: %d\n", fd, ret);
        LibcApi::close(fd);
        /* POSIX 出口：失败返回 -1 + errno（内部未设 errno 时按失败类型兜底） */
        errno = (ret == UBS_MALLOC_FAILED) ? ENOMEM : EIO;
        return -1;
    }
    if (useUb) {
        int event_fd = CreateEventFd();
        if (event_fd < 0) {
            const int savedErrno = errno;
            UBS_VLOG_ERR("eventfd create failed, errno: %d, errmsg: %s\n", savedErrno, Func::Error2Str(savedErrno));
            LibcApi::close(fd);
            errno = savedErrno;
            return -1;
        }
        socketPtr->event_fd_ = event_fd;
    }
    UBS_VLOG_TRACE("create ub socket(%d) success.", fd);
    ArraySet<Socket>::GetInstance().OverrideItem(fd, socketPtr.Get());
    return fd;
}

UBS_API int UB_API_WRAP(shutdown)(int fd, int how)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::shutdown(fd, how);
    }

    /* URMA socket 半关闭走 Shutdown 虚方法 (post SHUTDOWN / 收发门控); */
    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock.Get() != nullptr && sock->Type() == SocketProtocol::URMA) {
        return sock->Shutdown(how);
    }
    return LibcApi::shutdown(fd, how);
}

UBS_API int UB_API_WRAP(close)(int fd)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::close(fd);
    }
    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock.Get() != nullptr) {
        /* 建链中 close：先让 reactor 停止推进并移出监听（fd 归应用，不在此 close），再注销 ArraySet 并 close */
        if (sock->State() == SOCK_STAT_CONNECTING) {
            ConnDispatcher::Instance().Cancel(fd);
        }
        sock->State(SOCK_STAT_CLOSE);
        sock->OnLocalClose();
    }
    ArraySet<Socket>::GetInstance().OverrideItem(fd, nullptr);
    OnSocketClosed(fd);
    /* 有序关闭 — 本端即将 close, 发送 FIN-like CLOSE 通知对端 */
    if (sock.Get() != nullptr) {
        /* Pure TCP without URMA CQE, no need for fd reaping protection with delay closure, simply close.*/
        if (sock->Type() == SocketProtocol::TCP) {
            return LibcApi::close(fd);
        }
        /* PostCloseToPeer 未接管 fd：入延迟链表，由资源回收线程超时后统一真正 close。
         * 此处必须 return，避免与延迟关闭形成双重 close（fd 复用后会误关其它连接）。 */
        sock->DeferClose();

        if (sock->PostCloseToPeer()) {
            /* fd 号已被传输层占位接管, 由 hold 释放路径 close 归还;
             * 此处再 close 会把占位号提前还给内核, fd 复用防护窗口失效 */
            return 0;
        }
        return 0;
    }
    return LibcApi::close(fd);
}

UBS_API int UB_API_WRAP(accept)(int fd, struct sockaddr *address, socklen_t *address_len)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::accept(fd, address, address_len);
    }

    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock == nullptr) {
        return LibcApi::accept(fd, address, address_len);
    }
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    int ret = sockBase->Accept(sock, address, address_len);
    UBS_VLOG_DEBUG_EVERY_SECOND("accept() listen_fd=%d -> conn_fd=%d, protocol=%s", fd, ret,
                                sock->Type() == SocketProtocol::URMA ? "URMA" : "TCP");
    /* POSIX 出口：仅 UBS_ERROR（acceptor 未设置等内层异常）规范化为 -1，errno 已由内层设置 */
    if (ret == static_cast<int>(UBS_ERROR)) {
        return -1;
    }
    return ret;
}

UBS_API int UB_API_WRAP(accept4)(int fd, struct sockaddr *address, socklen_t *address_len, int flags)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::accept4(fd, address, address_len, flags);
    }

    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock == nullptr) {
        return LibcApi::accept4(fd, address, address_len, flags);
    }
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    int ret = sockBase->Accept(sock, address, address_len);
    UBS_VLOG_DEBUG_EVERY_SECOND("accept4() listen_fd=%d -> conn_fd=%d, protocol=%s, flags=0x%x", fd, ret,
                                sock->Type() == SocketProtocol::URMA ? "URMA" : "TCP", flags);
    /* POSIX 出口：仅 UBS_ERROR（acceptor 未设置等内层异常）规范化为 -1，errno 已由内层设置 */
    if (ret == static_cast<int>(UBS_ERROR)) {
        return -1;
    }
    /* accept4 的 flags 需由本层补到新建 fd 上：内核 accept 出来的 fd 不继承监听 fd 的
     * O_NONBLOCK/CLOEXEC，gRPC 等框架依赖此语义 */
    if (ret >= 0) {
        if ((flags & SOCK_NONBLOCK) != 0) {
            (void)SocketConnHelper::SetNonBlocking(ret);
        }
        if ((flags & SOCK_CLOEXEC) != 0) {
            const int fd_flags = LibcApi::fcntl(ret, F_GETFD);
            if (fd_flags >= 0) {
                (void)LibcApi::fcntl(ret, F_SETFD, fd_flags | FD_CLOEXEC);
            }
        }
    }
    return ret;
}

UBS_API int UB_API_WRAP(bind)(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
    UBS_VLOG_INFO("Binding to IP: %s, Port: %d\n", SocketConnHelper::ExtractIpFromSockAddr(addr).c_str(),
                  SocketConnHelper::ExtractPortFromSockAddr(addr));
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::bind(fd, addr, addrlen);
    }

    return LibcApi::bind(fd, addr, addrlen);
}

UBS_API int UB_API_WRAP(listen)(int fd, int backlog)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::listen(fd, backlog);
    }

    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock == nullptr) {
        return LibcApi::listen(fd, backlog);
    }
    if (sock->Type() == SocketProtocol::TCP) {
        return LibcApi::listen(fd, backlog);
    }
    sock->create_type_ = SOCK_CREATE_TYPE_LISTEN;
    UBS_VLOG_DEBUG("listen() fd=%d, protocol=URMA, backlog=%d", fd, backlog);
    int opt = 1;
    if (LibcApi::setsockopt(fd, IPPROTO_TCP, TCP_UB_SOCKET_HANDSHAKE, &opt, sizeof(opt)) < 0) {
        UBS_VLOG_INFO("Unable to enable ub handshake option, fallback to plain TCP.\n");
    }
    return LibcApi::listen(fd, backlog);
}

UBS_API int UB_API_WRAP(connect)(int fd, const struct sockaddr *address, socklen_t address_len)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::connect(fd, address, address_len);
    }
    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock == nullptr) {
        return LibcApi::connect(fd, address, address_len);
    }
    sock->create_type_ = SOCK_CREATE_TYPE_CONNECT;
    UBS_VLOG_DEBUG("connect() fd=%d, protocol=%s", fd,
                  sock->Type() == SocketProtocol::URMA ? "URMA" : "TCP");
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);

    /* full_async connect traffic splitting: only non-blocking fds, not pure TCP. */
    bool nonblocking = !SocketConnHelper::IsBlocking(fd);
    if (GlobalSetting::ClientAsyncConnectEnabled() && nonblocking && sock->Type() != SocketProtocol::TCP) {
        /* 建链中二次 connect：不重复提交，透传 libc 得到 EALREADY/EISCONN/0（对齐 POSIX） */
        if (sock->State() == SOCK_STAT_CONNECTING) {
            return LibcApi::connect(fd, address, address_len);
        }

        if (sockBase->ConnectAsync(sock, address, address_len) == 0) {
            errno = EINPROGRESS;
            return -1;
        }
        UBS_VLOG_WARN("async connect submit failed, fallback to sync connect, fd: %d\n", fd);
    }

    /* POSIX 出口：内层 Result 失败统一规范化为 -1 + errno（errno 由 urma 转换层设置）。
     * 调用前必须 errno = 0：内层存在只返回 Result 不设置 errno 的失败路径（如 connector 空指针/参数校验），
     * 若不重置，陈旧 errno 会透传掩盖 EIO 兜底。 */
    errno = 0;
    Result connect_ret = sockBase->Connect(sock, address, address_len);
    if (connect_ret != UBS_OK) {
        const int error = errno == 0 ? EIO : errno;
        if (error != EINPROGRESS && error != EALREADY && error != EISCONN) {
            const auto *peer = error == EFAULT ? nullptr : address;
            SocketConnHelper::LogClientConnectFailure(fd, peer, address_len, error);
        }
        errno = error;
        return -1;
    }
    return 0;
}

UBS_API ssize_t UB_API_WRAP(readv)(int fd, const struct iovec *iov, int iovcnt)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::readv(fd, iov, iovcnt);
    }
    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock == nullptr) {
        return LibcApi::readv(fd, iov, iovcnt);
    }
    UBS_VLOG_DEBUG_EVERY_SECOND("readv() fd=%d, protocol=%s", fd,
                                sock->Type() == SocketProtocol::URMA ? "URMA" : "TCP");
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    return sockBase->ReadV(sock, iov, iovcnt);
}

UBS_API ssize_t UB_API_WRAP(writev)(int fd, const struct iovec *iov, int iovcnt)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::writev(fd, iov, iovcnt);
    }
    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock == nullptr) {
        return LibcApi::writev(fd, iov, iovcnt);
    }
    UBS_VLOG_DEBUG_EVERY_SECOND("writev() fd=%d, protocol=%s", fd,
                                sock->Type() == SocketProtocol::URMA ? "URMA" : "TCP");
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    return sockBase->WriteV(sock, iov, iovcnt);
}

UBS_API ssize_t UB_API_WRAP(send)(int fd, const void *buf, size_t len, int flags)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::send(fd, buf, len, flags);
    }

    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock == nullptr) {
        UBS_VLOG_TRACE("send on fd(%d) not ubsocket, use libc send.", fd);
        if (GlobalSetting::UBS_DIRECT_IO_ENABLE) {
            return LibcApi::send(fd, buf, len, flags);
        }
        errno = EBADF;
        return -1;
    }
    if (len == 0) {
        return 0;
    }

    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    return sockBase->Send(sock, buf, len, flags);
}

UBS_API ssize_t UB_API_WRAP(recv)(int fd, void *buf, size_t len, int flags)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::recv(fd, buf, len, flags);
    }

    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock == nullptr) {
        UBS_VLOG_TRACE("recv on fd(%d) not ubsocket, use libc recv.", fd);
        if (GlobalSetting::UBS_DIRECT_IO_ENABLE) {
            return LibcApi::recv(fd, buf, len, flags);
        }
        errno = EBADF;
        return -1;
    }
    if (len == 0) {
        return 0;
    }

    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    return sockBase->Recv(sock, buf, len, flags);
}

UBS_API ssize_t UB_API_WRAP(read)(int fd, void *buf, size_t nbyte)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::read(fd, buf, nbyte);
    }

    return 0;
}

UBS_API ssize_t UB_API_WRAP(write)(int fd, const void *buf, size_t nbyte)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::write(fd, buf, nbyte);
    }
    return 0;
}

UBS_API ssize_t UB_API_WRAP(sendto)(int fd, const void *buf, size_t len, int flags, const struct sockaddr *dest_addr,
                                    socklen_t addrlen)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::sendto(fd, buf, len, flags, dest_addr, addrlen);
    }

    return 0;
}

UBS_API ssize_t UB_API_WRAP(recvfrom)(int fd, void *buf, size_t len, int flags, struct sockaddr *dest_addr,
                                      socklen_t *addrlen)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::recvfrom(fd, buf, len, flags, dest_addr, addrlen);
    }

    return 0;
}

UBS_API ssize_t UB_API_WRAP(sendmsg)(int fd, const struct msghdr *msg, int flags)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::sendmsg(fd, msg, flags);
    }

    /* 非 ubsocket 托管 fd 透传 libc，保证其他库的 sendmsg 语义不受影响。 */
    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock == nullptr) {
        return LibcApi::sendmsg(fd, msg, flags);
    }
    UBS_VLOG_DEBUG_EVERY_SECOND("sendmsg() fd=%d, protocol=%s", fd,
                                sock->Type() == SocketProtocol::URMA ? "URMA" : "TCP");
    if (msg == nullptr) {
        errno = EFAULT;
        return -1;
    }
    /* 已连接流式 socket 的 sendmsg 等价于 writev（msg_name/msg_control 为空，MSG_NOSIGNAL 等 flags 由
     * URMA 数据面天然满足），直接复用 WriteV 单入口。 */
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    return sockBase->WriteV(sock, msg->msg_iov, static_cast<int>(msg->msg_iovlen));
}

UBS_API ssize_t UB_API_WRAP(recvmsg)(int fd, struct msghdr *msg, int flags)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::recvmsg(fd, msg, flags);
    }

    /* 非 ubsocket 托管 fd 透传 libc，保证其他库的 recvmsg 语义不受影响。 */
    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock == nullptr) {
        return LibcApi::recvmsg(fd, msg, flags);
    }
    UBS_VLOG_DEBUG_EVERY_SECOND("recvmsg() fd=%d, protocol=%s", fd,
                                sock->Type() == SocketProtocol::URMA ? "URMA" : "TCP");
    if (msg == nullptr) {
        errno = EFAULT;
        return -1;
    }
    /* 已连接流式 socket 的 recvmsg 等价于 readv；URMA 数据面无辅助数据（ancillary data），
     * 故读完后清零 msg_controllen/msg_flags，模拟无 cmsg 返回的普通流读。 */
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    ssize_t ret = sockBase->ReadV(sock, msg->msg_iov, static_cast<int>(msg->msg_iovlen));
    if (ret >= 0) {
        if (msg->msg_control != nullptr) {
            msg->msg_controllen = 0;
        }
        msg->msg_flags = 0;
    }
    return ret;
}

UBS_API ssize_t UB_API_WRAP(sendfile)(int out_fd, int in_fd, off_t *offset, size_t count)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::sendfile64(out_fd, in_fd, offset, count);
    }

    return 0;
}

UBS_API ssize_t UB_API_WRAP(sendfile64)(int out_fd, int in_fd, off64_t *offset, size_t count)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::sendfile64(out_fd, in_fd, offset, count);
    }

    return 0;
}

UBS_API int UB_API_WRAP(fcntl)(int fd, int cmd, ...)
{
    return 0;
}

UBS_API int UB_API_WRAP(fcntl64)(int fd, int cmd, ...)
{
    return 0;
}

UBS_API int UB_API_WRAP(ioctl)(int fd, unsigned long request, ...)
{
    return 0;
}

UBS_API int UB_API_WRAP(setsockopt)(int fd, int level, int optname, const void *optval, socklen_t optlen)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::setsockopt(fd, level, optname, optval, optlen);
    }

    /* URMA 建链收尾后真实 fd 被 dup3 顶成 /dev/null：此时内核对本 fd 的任何 TCP 选项都回
     * ENOTSOCK，而 Envoy/libevent 之类框架在 noDelay()/keepAlive() 上对失败做 RELEASE_ASSERT
     * → 进程直接 abort（实测的「setsockopt 崩溃」）。这四项对 UB 数据面没有意义，按影子属性应答 0；
     * 尚未 dup3 时（建链中）真实 fd 仍是 TCP socket，选项照旧打到内核，保留握手期语义。 */
    if (level == IPPROTO_TCP &&
        (optname == TCP_NODELAY || optname == TCP_KEEPIDLE || optname == TCP_KEEPINTVL ||
         optname == TCP_KEEPCNT)) {
        SocketPtr tcpSock = ArraySet<Socket>::GetInstance().GetItem(fd);
        if (tcpSock != nullptr && tcpSock->Type() == SocketProtocol::URMA && tcpSock->FdDuplicated()) {
            return 0;
        }
    }

    /* SO_LINGER: 传输后端影子配置 (URMA 用于控制 close 行为), 其余 socket 类型透传内核。 */
    if (level == SOL_SOCKET && optname == SO_LINGER) {
        SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
        if (sock != nullptr && sock->Type() == SocketProtocol::URMA) {
            if (optval == nullptr || optlen < sizeof(struct linger)) {
                errno = EINVAL;
                return -1;
            }
            if (sock->SetLingerOpt(*static_cast<const struct linger *>(optval)) == 0) {
                return 0;
            }
        }
    }

    return LibcApi::setsockopt(fd, level, optname, optval, optlen);
}

static int GetNativeSockOpt(int fd, int level, int optname, void *optval, socklen_t *optlen)
{
    if (level != static_cast<int>(UbsocketLevel::SOL_UB) ||
        optname != static_cast<int>(UbSocketOpt::UBS_OPT_PROTOCOL)) {
        return LibcApi::getsockopt(fd, level, optname, optval, optlen);
    }
    if (optval == nullptr || optlen == nullptr || *optlen < sizeof(int)) {
        errno = EINVAL;
        return -1;
    }

    auto getSocketInt = [fd](int option, int &value) {
        socklen_t size = sizeof(value);
        if (LibcApi::getsockopt(fd, SOL_SOCKET, option, &value, &size) != 0) {
            return -1;
        }
        if (size != sizeof(value)) {
            errno = EOPNOTSUPP;
            return -1;
        }
        return 0;
    };
    int domain = 0;
    int type = 0;
    int protocol = 0;
    if (getSocketInt(SO_DOMAIN, domain) != 0 || getSocketInt(SO_TYPE, type) != 0 ||
        getSocketInt(SO_PROTOCOL, protocol) != 0) {
        return -1;
    }
    if ((domain != AF_INET && domain != AF_INET6) || type != SOCK_STREAM || protocol != IPPROTO_TCP) {
        errno = EOPNOTSUPP;
        return -1;
    }
    const int ubProtocol = static_cast<int>(UbsocketProtocol::TCP);
    std::memcpy(optval, &ubProtocol, sizeof(ubProtocol));
    *optlen = sizeof(ubProtocol);
    return 0;
}

UBS_API int UB_API_WRAP(getsockname)(int fd, struct sockaddr *name, socklen_t *namelen)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::getsockname(fd, name, namelen);
    }
    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock == nullptr) {
        /* 未托管 fd：保持上游既有语义 —— 开了 UBS_DIRECT_IO_ENABLE 才透传 libc */
        if (GlobalSetting::UBS_DIRECT_IO_ENABLE) {
            return LibcApi::getsockname(fd, name, namelen);
        }
        errno = EBADF;
        return -1;
    }
    if (name == nullptr || namelen == nullptr) {
        errno = EFAULT;
        return -1;
    }
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    if (sockBase != nullptr && sockBase->GetSockName(name, namelen)) {
        return 0;
    }
    /* 尚未 dup3（监听 fd / 建链中）或抓快照失败：真实 fd 还能回答 */
    return LibcApi::getsockname(fd, name, namelen);
}

UBS_API int UB_API_WRAP(getpeername)(int fd, struct sockaddr *name, socklen_t *namelen)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::getpeername(fd, name, namelen);
    }
    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock == nullptr) {
        /* 未托管 fd：保持上游既有语义 —— 开了 UBS_DIRECT_IO_ENABLE 才透传 libc */
        if (GlobalSetting::UBS_DIRECT_IO_ENABLE) {
            return LibcApi::getpeername(fd, name, namelen);
        }
        errno = EBADF;
        return -1;
    }
    if (name == nullptr || namelen == nullptr) {
        errno = EFAULT;
        return -1;
    }
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    if (sockBase != nullptr && sockBase->GetPeerName(name, namelen)) {
        return 0;
    }
    return LibcApi::getpeername(fd, name, namelen);
}

UBS_API int UB_API_WRAP(getsockopt)(int fd, int level, int optname, void *optval, socklen_t *optlen)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return GetNativeSockOpt(fd, level, optname, optval, optlen);
    }

    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock == nullptr) {
        return GetNativeSockOpt(fd, level, optname, optval, optlen);
    }
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);

    /* SO_LINGER: URMA 影子配置回读 */
    if (level == SOL_SOCKET && optname == SO_LINGER && sock->Type() == SocketProtocol::URMA) {
        if (optval == nullptr || optlen == nullptr || *optlen < sizeof(struct linger)) {
            errno = EINVAL;
            return -1;
        }
        struct linger value = {};
        if (sock->GetLingerOpt(value) == 0) {
            *static_cast<struct linger *>(optval) = value;
            *optlen = sizeof(struct linger);
            return 0;
        }
    }

    if (level == SOL_SOCKET && optname == SO_ERROR && sock->Type() == SocketProtocol::URMA) {
        if (optval == nullptr || optlen == nullptr || *optlen < sizeof(int)) {
            errno = EINVAL;
            return -1;
        }
        /* 1) 记录过建链失败原因：读后清零直接报告（URMA 协商失败时内核 SO_ERROR 是 0）
         * 2) fd 已被 dup3 顶成 /dev/null：内核问不到，按连接状态回答
         * 3) 其余（fd 仍是真 socket，例如建链中）：交给内核，那里才有 pending connect 结果 */
        int err = sockBase->TakeConnectError();
        const bool dropped = sock->FdDuplicated();
        if (err == 0 && dropped) {
            err = (sock->State() == SOCK_STAT_BROKEN) ? ECONNRESET : 0;
        }
        if (err != 0 || dropped) {
            *static_cast<int *>(optval) = err;
            *optlen = sizeof(int);
            return 0;
        }
    }

    if (level < static_cast<int>(UbsocketLevel::SOL_UB)) {
        return LibcApi::getsockopt(fd, level, optname, optval, optlen);
    }

    int ret = sockBase->GetSockOpt(fd, level, optname, optval, optlen);
    if (ret == 0 && optname == static_cast<int>(UbSocketOpt::UBS_OPT_PROTOCOL) && optval != nullptr &&
        optlen != nullptr && *optlen >= sizeof(int)) {
        int proto = *static_cast<int *>(optval);
        UBS_VLOG_DEBUG("getsockopt() fd=%d, UBS_OPT_PROTOCOL=%d (%s)", fd, proto,
                      proto == static_cast<int>(UbsocketProtocol::URMA) ? "URMA" : "other");
    }
    return ret;
}
