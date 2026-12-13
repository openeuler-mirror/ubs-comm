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
#include "posix_urma_common.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

int main(int argc, char **argv)
{
    int port = (argc > 1) ? std::atoi(argv[1]) : 10001;
    const char *ip = (argc > 2) ? argv[2] : "127.0.0.1";

    /* 零侵入：libubsocket 的 constructor 读取 UBS_ALLOWED_PROTOCOL 自动初始化，无需显式 init。
     * AF_SMC 域触发 ubsocket 走 URMA 数据面（socket() 由 LD_PRELOAD 劫持） */
    posix_urma::print_hijack_status();
    posix_urma::enable_debug_log();
    int listen_fd = socket(AF_SMC, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        std::perror("socket");
        return 1;
    }
    std::printf("[server] listen_fd=%d protocol=%s\n", listen_fd,
                posix_urma::protocol_name(posix_urma::socket_protocol(listen_fd)));

    if (posix_urma::set_nonblocking(listen_fd) < 0) {
        std::perror("set_nonblocking");
        return 1;
    }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        std::fprintf(stderr, "invalid ip: %s\n", ip);
        return 1;
    }

    if (bind(listen_fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        std::perror("bind");
        return 1;
    }
    if (listen(listen_fd, 16) < 0) {
        std::perror("listen");
        return 1;
    }
    std::printf("[server] listening on %s:%d (URMA)\n", ip, port);

    struct sockaddr_in peer {};
    socklen_t peer_len = sizeof(peer);
    int conn_fd = posix_urma::accept_ready(listen_fd, reinterpret_cast<struct sockaddr *>(&peer), &peer_len);
    if (conn_fd < 0) {
        std::perror("accept");
        return 1;
    }
    std::printf("[server] accepted conn_fd=%d protocol=%s\n", conn_fd,
                posix_urma::protocol_name(posix_urma::socket_protocol(conn_fd)));

    if (posix_urma::set_nonblocking(conn_fd) < 0) {
        std::perror("set_nonblocking");
        return 1;
    }

    /* echo 循环：readv 收 / writev 回（数据面走 URMA） */
    char buf[256];
    for (;;) {
        ssize_t n = posix_urma::read_buf(conn_fd, buf, sizeof(buf));
        if (n < 0) {
            std::perror("readv");
            break;
        }
        if (n == 0) {
            std::printf("[server] client closed\n");
            break;
        }
        std::printf("[server] received %zd bytes: %.*s\n", n, static_cast<int>(n), buf);
        ssize_t w = posix_urma::write_buf(conn_fd, buf, static_cast<size_t>(n));
        if (w != n) {
            std::fprintf(stderr, "[server] echo failed: wrote %zd/%zd errno=%d\n", w, n, errno);
            break;
        }
        std::printf("[server] echoed %zd bytes\n", w);
    }

    close(conn_fd);
    close(listen_fd);
    /* 退出时无需显式 uninit：libubsocket 资源随进程结束由 OS 统一回收。 */
    return 0;
}
