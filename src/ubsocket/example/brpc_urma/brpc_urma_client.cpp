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
 * brpc echo client，通过 LD_PRELOAD 透明劫持 POSIX 接口走 URMA 数据面（说明同 brpc_urma_server.cpp）。
 */

#include <gflags/gflags.h>
#include <brpc/channel.h>
#include <butil/logging.h>

#include <unistd.h>

#include "echo.pb.h"
#include "../posix_urma/posix_urma_common.h"

DEFINE_string(attachment, "", "Carry this along with requests");
DEFINE_string(protocol, "baidu_std", "Protocol type. Defined in src/brpc/options.proto");
DEFINE_string(connection_type, "", "Connection type. Available values: single, pooled, short");
DEFINE_string(server, "127.0.0.1:8000", "IP Address of server");
DEFINE_string(load_balancer, "", "The algorithm for load balancing");
DEFINE_int32(timeout_ms, 100, "RPC timeout in milliseconds");
DEFINE_int32(max_retry, 3, "Max retries(not including the first RPC)");
DEFINE_int32(interval_ms, 1000, "Milliseconds between consecutive requests");

int main(int argc, char *argv[])
{
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);

    /* 零侵入初始化：UBS_ALLOWED_PROTOCOL 已由 constructor 自动加载，无需显式 init。 */
    posix_urma::print_hijack_status();
    posix_urma::enable_debug_log();

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = FLAGS_protocol;
    options.connection_type = FLAGS_connection_type;
    options.timeout_ms = FLAGS_timeout_ms;
    options.max_retry = FLAGS_max_retry;
    if (channel.Init(FLAGS_server.c_str(), FLAGS_load_balancer.c_str(), &options) != 0) {
        LOG(ERROR) << "Fail to initialize channel";
        return -1;
    }

    example::EchoService_Stub stub(&channel);

    int log_id = 0;
    while (!brpc::IsAskedToQuit()) {
        example::EchoRequest request;
        example::EchoResponse response;
        brpc::Controller cntl;

        request.set_message("hello urma");
        cntl.set_log_id(log_id++);
        if (!FLAGS_attachment.empty()) {
            cntl.request_attachment().append(FLAGS_attachment);
        }

        stub.Echo(&cntl, &request, &response, nullptr);
        if (cntl.Failed()) {
            LOG(WARNING) << "Fail to send EchoRequest, " << cntl.ErrorText();
        } else {
            LOG(INFO) << "Received response from " << cntl.remote_side() << " to " << cntl.local_side()
                      << ": " << response.message() << " latency=" << cntl.latency_us() << "us";
        }
        usleep(FLAGS_interval_ms * 1000L);
    }

    /* 退出时无需显式 uninit：libubsocket 资源随进程结束由 OS 统一回收。 */
    return 0;
}
