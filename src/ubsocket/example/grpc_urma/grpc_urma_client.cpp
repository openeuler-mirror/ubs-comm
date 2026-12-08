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
 * URMA-over-gRPC client example (POSIX interface transparent hijacking).
 *
 * See grpc_urma_server.cpp for the full mechanism. Same requirements:
 *   UBS_ALLOWED_PROTOCOL=ub_rm_rtp GRPC_UBSOCKET_ENABLE=1 LD_PRELOAD=<run>/libubsocket.so ./grpc_urma_client
 */

#include <cstdio>
#include <string>

#include <grpcpp/grpcpp.h>

#include "echo.grpc.pb.h"
#include "../posix_urma/posix_urma_common.h"

using grpc::Channel;
using grpc::ClientContext;
using grpc::Status;

namespace {

constexpr char kDefaultTarget[] = "127.0.0.1:8000";

} // namespace

int main(int argc, char **argv)
{
    std::string target = kDefaultTarget;
    if (argc > 1) {
        target = argv[1];
    }
    std::string message = "hello urma over grpc";
    if (argc > 2) {
        message = argv[2];
    }

    /* gRPC 1.60 默认走 EventEngine 建链路径，会绕过 LD_PRELOAD 劫持，必须关闭（见补丁头注释）。 */
    posix_urma::disable_event_engine_experiments();
    posix_urma::print_hijack_status();
    posix_urma::enable_debug_log();

    /* target 必须为 IPv4 地址（127.0.0.1:8000），AF_SMC 适配仅覆盖 AF_INET。 */
    std::shared_ptr<Channel> channel = grpc::CreateChannel(target, grpc::InsecureChannelCredentials());
    ubsocket::example::EchoService::Stub stub(channel);

    ubsocket::example::EchoRequest request;
    request.set_message(message);
    ubsocket::example::EchoResponse response;

    ClientContext context;
    Status status = stub.Echo(&context, request, &response);

    if (status.ok()) {
        std::fprintf(stderr, "[client] echo ok: \"%s\"\n", response.message().c_str());
    } else {
        std::fprintf(stderr, "[client] echo failed: %s (code=%d)\n",
                     status.error_message().c_str(), static_cast<int>(status.error_code()));
    }

    /* 退出时无需显式 uninit：libubsocket 资源随进程结束由 OS 统一回收。 */
    return status.ok() ? 0 : 1;
}
