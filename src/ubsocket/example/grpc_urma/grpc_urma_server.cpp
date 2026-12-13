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
/*
 * URMA-over-gRPC server example (POSIX interface transparent hijacking).
 *
 * Unlike the brpc example, this program does NOT link libubsocket and does NOT
 * pass a custom socket factory to gRPC. Instead:
 *   - gRPC is patched (grpc-1.60.0-urma-posix-hijack.patch) so that, when the
 *     env var GRPC_UBSOCKET_ENABLE=1, its TCP sockets are created with AF_SMC.
 *   - libubsocket.so is injected via LD_PRELOAD and hijacks socket/accept/
 *     readv/writev/sendmsg/recvmsg/epoll_* to move the data plane to URMA.
 *
 * Run:
 *   UBS_ALLOWED_PROTOCOL=ub_rm_rtp GRPC_UBSOCKET_ENABLE=1 LD_PRELOAD=<run>/libubsocket.so ./grpc_urma_server
 *
 * The listen address must be an IPv4 address (default 127.0.0.1:8000): the
 * AF_SMC adaptation only overrides AF_INET, so binding a wildcard "0.0.0.0"
 * would make gRPC try the IPv6 dual-stack [::] path first and fall back to TCP.
 */

#include <cstdio>
#include <cstdlib>
#include <string>

#include <grpcpp/grpcpp.h>
#include <grpcpp/health_check_service_interface.h>

#include "echo.grpc.pb.h"
#include "../posix_urma/posix_urma_common.h"

using grpc::Server;
using grpc::ServerBuilder;
using grpc::ServerContext;
using grpc::Status;

namespace {

constexpr char kDefaultListenAddr[] = "127.0.0.1:8000";

/* EchoService 实现：原样返回请求中的 message。 */
class EchoServiceImpl final : public ubsocket::example::EchoService::Service {
public:
    Status Echo(ServerContext *context, const ubsocket::example::EchoRequest *request,
                ubsocket::example::EchoResponse *response) override
    {
        (void)context;
        response->set_message(request->message());
        return Status::OK;
    }
};

} // namespace

int main(int argc, char **argv)
{
    std::string listen_addr = kDefaultListenAddr;
    if (argc > 1) {
        listen_addr = argv[1];
    }

    /* gRPC 1.60 默认走 EventEngine 建链路径，会绕过 LD_PRELOAD 劫持，必须关闭（见补丁头注释）。 */
    posix_urma::disable_event_engine_experiments();
    posix_urma::print_hijack_status();
    posix_urma::enable_debug_log();

    EchoServiceImpl service;

    /* 关掉 gRPC 自带的 health checking，示例不需要；也避免额外的本地 socket 探测。 */
    grpc::EnableDefaultHealthCheckService(false);

    ServerBuilder builder;
    /* 必须为 IPv4 地址：AF_SMC 适配仅覆盖 AF_INET（见补丁头注释）。 */
    builder.AddListeningPort(listen_addr, grpc::InsecureServerCredentials());
    builder.RegisterService(&service);

    std::unique_ptr<Server> server(builder.BuildAndStart());
    if (server == nullptr) {
        std::fprintf(stderr, "BuildAndStart failed, listen_addr=%s\n", listen_addr.c_str());
        return 1;
    }

    std::fprintf(stderr, "[server] listening on %s (URMA enabled via POSIX hijack)\n", listen_addr.c_str());
    server->Wait();

    /* 退出时无需显式 uninit：libubsocket 资源随进程结束由 OS 统一回收。 */
    return 0;
}
