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
#include "direct_urma_common.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

int main(int argc, char **argv)
{
    const char *ip = (argc > 1) ? argv[1] : "127.0.0.1";
    int port = (argc > 2) ? std::atoi(argv[2]) : 10001;
    const char *msg = (argc > 3) ? argv[3] : "hello from direct urma client";

    if (direct_urma::init() != 0) {
        return 1;
    }

    /* 直连 ubsocket_socket：AF_SMC 域触发 ubsocket 走 URMA 数据面（不依赖 LD_PRELOAD） */
    int fd = ubsocket_socket(AF_SMC, SOCK_STREAM, 0);
    if (fd < 0) {
        std::perror("ubsocket_socket");
        return 1;
    }
    std::printf("[client] fd=%d protocol=%s\n", fd, direct_urma::protocol_name(direct_urma::socket_protocol(fd)));

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        std::fprintf(stderr, "invalid ip: %s\n", ip);
        return 1;
    }

    /* 阻塞 connect（URMA 建链在此完成） */
    if (ubsocket_connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        std::perror("ubsocket_connect");
        return 1;
    }
    std::printf("[client] connected to %s:%d\n", ip, port);

    if (direct_urma::set_nonblocking(fd) < 0) {
        std::perror("set_nonblocking");
        return 1;
    }

    size_t msg_len = std::strlen(msg);
    ssize_t w = direct_urma::write_buf(fd, msg, msg_len);
    if (w != static_cast<ssize_t>(msg_len)) {
        std::fprintf(stderr, "writev failed: wrote %zd/%zu errno=%d\n", w, msg_len, errno);
        return 1;
    }
    std::printf("[client] sent %zd bytes: %s\n", w, msg);

    char buf[256];
    ssize_t n = direct_urma::read_buf(fd, buf, sizeof(buf));
    if (n < 0) {
        std::perror("readv");
        return 1;
    }
    if (n == 0) {
        std::printf("[client] server closed\n");
        return 1;
    }
    std::printf("[client] received %zd bytes: %.*s\n", n, static_cast<int>(n), buf);

    if (static_cast<size_t>(n) == msg_len && std::memcmp(buf, msg, msg_len) == 0) {
        std::printf("[client] echo matches, URMA round-trip OK\n");
    } else {
        std::printf("[client] echo MISMATCH\n");
        return 1;
    }

    ubsocket_close(fd);
    direct_urma::uninit();
    return 0;
}
