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
 * brpc echo server，通过 LD_PRELOAD 透明劫持 POSIX 接口走 URMA 数据面。
 *
 * 与 posix_urma_server 一样，本程序「不链接」 libubsocket：
 *   - 数据面：socket/connect/accept/readv/writev/epoll_* 由 LD_PRELOAD=libubsocket.so 劫持；
 *   - 零侵入初始化：libubsocket 的 constructor 读取 UBS_ALLOWED_PROTOCOL 自动 ubsocket_init()。
 *
 * 关键：brpc 需先打 AF_SMC 适配补丁（brpc-1.15.0-urma-posix-hijack.patch），
 * 启动时加 -ubsocket_enable=true 让它以 AF_SMC 建流式 socket（ubsocket 以 domain == AF_SMC 触发 URMA）。
 * brpc 1.15.0 本身用 accept()（非 accept4()），故监听侧 accept 出来的连接 fd 也由 ubsocket 注册为 URMA socket。
 */

#include <gflags/gflags.h>
#include <brpc/server.h>
#include <butil/logging.h>

#include "echo.pb.h"
#include "../posix_urma/posix_urma_common.h"

DEFINE_string(server, "0.0.0.0:8000", "IP Address of server");
DEFINE_int32(idle_timeout_s, -1, "Connection closed after being idle for this many seconds");

namespace example {

class EchoServiceImpl : public EchoService {
public:
    EchoServiceImpl() {}
    virtual ~EchoServiceImpl() {}

    virtual void Echo(google::protobuf::RpcController *cntl_base, const EchoRequest *request,
                      EchoResponse *response, google::protobuf::Closure *done)
    {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller *cntl = static_cast<brpc::Controller *>(cntl_base);
        response->set_message(request->message());
        cntl->set_response_compress_type(cntl->request_compress_type());
    }
};

} // namespace example

int main(int argc, char *argv[])
{
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);

    /* 零侵入初始化：UBS_ALLOWED_PROTOCOL 已由 constructor 自动加载，无需显式 init。 */
    posix_urma::print_hijack_status();
    posix_urma::enable_debug_log();

    brpc::Server server;
    example::EchoServiceImpl echo_service_impl;
    if (server.AddService(&echo_service_impl, brpc::SERVER_DOESNT_OWN_SERVICE) != 0) {
        LOG(ERROR) << "Fail to add service";
        return -1;
    }

    brpc::ServerOptions options;
    options.idle_timeout_sec = FLAGS_idle_timeout_s;
    if (server.Start(FLAGS_server.c_str(), &options) != 0) {
        LOG(ERROR) << "Fail to start EchoServer";
        return -1;
    }

    LOG(INFO) << "EchoServer is running on " << FLAGS_server << " (URMA via LD_PRELOAD)";
    server.RunUntilAskedToQuit();
    /* 退出时无需显式 uninit：libubsocket 资源随进程结束由 OS 统一回收。 */
    return 0;
}
