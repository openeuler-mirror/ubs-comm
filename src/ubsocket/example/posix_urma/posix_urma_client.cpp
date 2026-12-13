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
    const char *ip = (argc > 1) ? argv[1] : "127.0.0.1";
    int port = (argc > 2) ? std::atoi(argv[2]) : 10001;
    const char *msg = (argc > 3) ? argv[3] : "hello from posix urma client";

    /* 零侵入：libubsocket 的 constructor 读取 UBS_ALLOWED_PROTOCOL 自动初始化，无需显式 init。
     * AF_SMC 域触发 ubsocket 走 URMA 数据面（socket() 由 LD_PRELOAD 劫持） */
    posix_urma::print_hijack_status();
    posix_urma::enable_debug_log();
    int fd = socket(AF_SMC, SOCK_STREAM, 0);
    if (fd < 0) {
        std::perror("socket");
        return 1;
    }
    std::printf("[client] fd=%d protocol=%s\n", fd, posix_urma::protocol_name(posix_urma::socket_protocol(fd)));

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        std::fprintf(stderr, "invalid ip: %s\n", ip);
        return 1;
    }

    /* 阻塞 connect（URMA 建链在此完成） */
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        std::perror("connect");
        return 1;
    }
    std::printf("[client] connected to %s:%d\n", ip, port);

    /* 非阻塞 + readv/writev：对齐 brpc 语义，避免陈旧 errno */
    if (posix_urma::set_nonblocking(fd) < 0) {
        std::perror("set_nonblocking");
        return 1;
    }

    size_t msg_len = std::strlen(msg);
    ssize_t w = posix_urma::write_buf(fd, msg, msg_len);
    if (w != static_cast<ssize_t>(msg_len)) {
        std::fprintf(stderr, "writev failed: wrote %zd/%zu errno=%d\n", w, msg_len, errno);
        return 1;
    }
    std::printf("[client] sent %zd bytes: %s\n", w, msg);

    char buf[256];
    ssize_t n = posix_urma::read_buf(fd, buf, sizeof(buf));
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

    close(fd);
    /* 退出时无需显式 uninit：libubsocket 资源随进程结束由 OS 统一回收。 */
    return 0;
}
