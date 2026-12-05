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
#ifndef UBS_COMM_UBSOCKET_PROF_H
#define UBS_COMM_UBSOCKET_PROF_H

#include <cstdint>
#include <cstring>
#include <ctime>

#ifdef __cplusplus
extern "C" {
#endif

extern int ubsocket_prof_enabled;
extern uint64_t ubsocket_arm_cpu_freq;

enum ProfilingTPId : uint32_t {
    CORE_CONNECT = 0,
    CORE_ACCEPT,
    CORE_WRITE,
    CORE_READ,

    CORE_READ_EAGAIN,
    CORE_READ_POLL_RX,
    CORE_READ_HANDLE_BUF,
    CORE_READ_RX_DATA_SET,
    CORE_READ_REARM,
    CORE_EPOLL_REARM,
    CORE_EPOLL_POLL_RX,
    CORE_EPOLL_ALLOC_BUF,
    CORE_EPOLL_POST_RX,
    CORE_PROCESS_JRF_END,
    CORE_EPOLL_ENQUEUE,
    CORE_WRITE_POLL_TX,
    CORE_WRITE_POST_SEND,
    CORE_WRITE_BUILD_IOV,
    CORE_WRITE_MEM_COPY,
    CORE_WRITE_POLL_CQE,
    CORE_WRITE_DO_TX_POLL,
    CORE_WRITE_REARM,
    CORE_WRITE_POLL_TX_FIRST,
    CORE_WRITE_POLL_TX_SECOND,
    CORE_WRITE_POLL_TX_THIRD,
    // 当前为了快速分析CTP性能，brpc复用ubsocket打点和cli查询能力, 点位先放一起。后续有需要考虑解耦开
    BRPC_CLIENT_CALL,
    BRPC_SERIALIZE,
    BRPC_WRITEV,
    BRPC_DESERIALIZE,
    BRPC_READV,
    BRPC_READV_EAGAIN,
    BRPC_SERVER_PROCESS_REQ,
    BRPC_CLIENT_PROCESS_RSP,

    CORE_WRITE_ALLOC_TX_BUF,

    CORE_WRITE_POLL_CQE_DECREF,
    CORE_WRITE_POLL_CQE_FREE,

    CORE_READ_RX_DATA_SET_REARM,
    CORE_READ_RX_DATA_SET_RECV,

    // urma_socket打点
    URMA_ALLOC_SEND_BUF,     // 申请send_buf
    URMA_INLINE_MEM_CPY,     // 小IOmemcpy耗时
    URMA_INLINE_POST,        // 小IO POST_WRITE/POST_SEND 提交耗时
    URMA_INLINE_ACK_PROC,    // 小IO WRITE_IN_BAND_ACK 处理耗时
    URMA_FULL_IO_INLINE,     // 小IO通信处理完整流程用时
    URMA_FULL_IO_LARGE,      // 大IO通信处理完整流程用时
    _URMA_TX_PLAN_THRESHOLD, // Threshold tx_plan build耗时
    _URMA_TX_PLAN_MERGE,     // Merge tx_plan build耗时
    _URMA_TX_PLAN_COMPOSE,   // Compose tx_plan build耗时
    _URMA_IMM_REACH_PROC,    // 接收端收到IMM数据处理用时
    _URMA_LARGE_DATA_PULL,   // 接收端拉起数据块用时
    _URMA_PULL_FINISH_PROC,  // 接收端收到ru 拉取
    _URMA_DEAL_SLOT_DATA,    // slot数据准备完成到读取时间
    _URMA_DEAL_SLOT_DATA_INLINE, // 小包(WRITE_IN_BAND): inline数据就绪 -> 应用readv 时间（start=ProcessDataReached）
    __URMA_IMPORT_REMOTE_SEG,    // 接收端 ImportRemoteSegments 导入远端段耗时
    __URMA_ALLOC_READ_BLOCKS,    // 接收端 AllocBlocksForReq 为 read 分配 block 耗时
    _URMA_DEAL_SLOT_DATA_LARGE,  // 大包(PRE_WRITE): read完成(数据就绪) -> 应用readv 时间（start=ProcessDataReadFinished）
    __URMA_SLOT_EPOLL_PROC,      // slot数据准备完到收到epoll事件时间
    ___URMA_EVENT_WRITE,         // event_fd wr
    ___URMA_EVENT_CLOSED,        // socket closed notify
    __URMA_DEAL_EPOLL_EVENT,     // epoll事件处理用时
    __URMA_EPOLL_DRAIN_PENDING,  // epoll_wait入口先吐出未放下可读事件 DrainPendingReadable 耗时

    // UBS_TX_PLAN_MODE=auto 时的 plan_builder 选择次数（success_count）；TPS = TX Plan Select
    _URMA_TPS_THR, // threshold
    _URMA_TPS_MRG, // merge
    _URMA_TPS_CMP, // compose

    UB_DESTROY_RES, // UrmaSocket::DestroyUrmaResources 时长
    URMA_INLINE_CQE_RELEASE, // shared 小IO 发送完成 CQE 释放 send_buf 耗时
    URMA_LARGE_ACK_PROC,     // 大IO POST_WRITE ACK 处理耗时

    /* TX FC idle reclaim profiling: measure each hot-path segment to locate the
     * regression source. All use PROF_START/PROF_END (cntvct_el0, zero overhead
     * when ubsocket_prof_enabled == 0). */
    URMA_TX_FC_CHARGE,           // AcquireCredit + IncreaseTxInflight 总耗时
    URMA_TX_FC_ACK,              // DecreaseTxInflight + ReleaseTxCreditWithLedger 总耗时
    URMA_TX_FC_DENY,             // deny 路径总耗时 (Park+ShardReclaim+AcquireCredit retry)
    URMA_TX_FC_RECLAIM_SCAN,     // ReclaimIdleSockets 扫描耗时
    URMA_TX_FC_CHARGE_INFLIGHT,  // IncreaseTxInflight 单独耗时 (fetch_add + timeNs)
    URMA_TX_FC_ACK_INFLIGHT,     // DecreaseTxInflight 单独耗时 (CAS + timeNs)

    // count the number of ProfilingTPId
    UBSOCKET_PROF_COUNT,
};

/* extra prof type: none or urma (底层库性能统计) */
typedef enum {
    EXTRA_PROF_NONE = 0, /* 不启用额外性能统计 */
    EXTRA_PROF_URMA = 1, /* 启用 urma 库性能统计 */
} extra_prof_type_t;

typedef struct {
    uint32_t tracepoint_count;         /* how many trace points to be recorded */
    int32_t enable_dump;               /* dump to file or not */
    const char *dump_file_path;        /* dump file path */
    uint16_t dump_interval_min;        /* dump interval in min */
    extra_prof_type_t extra_prof_type; /* 额外性能统计类型 */
} ubsocket_prof_option_t;

int ubsocket_prof_init(ubsocket_prof_option_t *option);

int ubsocket_prof_uninit();

/* 高性能打点接口（默认）- 使用 thread_local，无锁写入 */
int ubsocket_prof_record(uint32_t tracepoint_id, const char *tracepoint_name, uint64_t timestamp, bool good);

int ubsocket_prof_combind(char **out_buf);

void ubsocket_prof_reset();

/*
 * ubsocket_get_timeNs_compile
 * 受 UBS_SPLIT_TRACE_ENABLED_COMPILE 控制，编译时未使能，无法使用
 * 
 * ubsocket_get_timeNs
 * 受到 ubsocket_prof_enabled 控制，只用于 高性能打点宏
 * 主流程中不调用该函数
 */
#ifdef UBS_SPLIT_TRACE_ENABLED_COMPILE
#define PROF_TRACE_TIMESTAMP_DEFINE(timestamp) uint64_t #timestamp = 0
#define PROF_TRACE_TIMESTAMP(timestamp) uint64_t #timestamp = ubsocket_get_timeNs_compile()
#define PROF_TRACE_TIMESTAMP_ASSIGN(timestamp) #timestamp = ubsocket_get_timeNs_compile()

#if defined(ENABLE_CPU_MONOTONIC) && defined(__aarch64__)
#define ubsocket_get_timeNs_compile()                              \
    ({                                                             \
        uint64_t _timeValue = 0;                                   \
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(_timeValue)); \
        _timeValue * 1000L / ubsocket_arm_cpu_freq;                \
    })
#else
#define ubsocket_get_timeNs_compile()                                                 \
    ({                                                                                \
        uint64_t _result = 0;                                                         \
        do {                                                                          \
            struct timespec _tpDelay = {0, 0};                                        \
            clock_gettime(CLOCK_MONOTONIC, &_tpDelay);                                \
            _result = (uint64_t)(_tpDelay.tv_sec * 1000000000ULL + _tpDelay.tv_nsec); \
        } while (0);                                                                  \
        _result;                                                                      \
    })
#endif
#else // UBS_SPLIT_TRACE_ENABLED_COMPILE

#define PROF_TRACE_TIMESTAMP_DEFINE(timestamp) \
    do {                                       \
    } while (0)
#define PROF_TRACE_TIMESTAMP(timestamp) \
    do {                                \
    } while (0)
#define PROF_TRACE_TIMESTAMP_ASSIGN(timestamp) \
    do {                                       \
    } while (0)

#define ubsocket_get_timeNs_compile() 0
#endif // UBS_SPLIT_TRACE_ENABLED_COMPILE

static __always_inline uint64_t ubsocket_get_timeNs()
{
#if defined(ENABLE_CPU_MONOTONIC) && defined(__aarch64__)
    uint64_t timeValue = 0;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(timeValue));
    return timeValue * 1000L / ubsocket_arm_cpu_freq;
#else
    struct timespec tpDelay = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &tpDelay);
    return tpDelay.tv_sec * 1000000000ULL + tpDelay.tv_nsec;
#endif
}

/* 高性能打点宏（默认）*/
#define PROF_START(TP_ID)                           \
    uint64_t tpBegin##TP_ID = 0;                    \
    do {                                            \
        if (ubsocket_prof_enabled == 1) {           \
            tpBegin##TP_ID = ubsocket_get_timeNs(); \
        }                                           \
    } while (0)

#define PROF_END(TP_ID, GOOD)                                                                  \
    do {                                                                                       \
        if (ubsocket_prof_enabled == 1) {                                                      \
            ubsocket_prof_record(TP_ID, #TP_ID, ubsocket_get_timeNs() - tpBegin##TP_ID, GOOD); \
        }                                                                                      \
    } while (0)

#define PROF_RECORD(TP_ID, TP_NUM, GOOD)                       \
    do {                                                       \
        if (ubsocket_prof_enabled == 1) {                      \
            ubsocket_prof_record(TP_ID, #TP_ID, TP_NUM, GOOD); \
        }                                                      \
    } while (0)

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#include <ostream>
/*
 * 获取额外性能统计信息（如 urma 库统计），直接写入 stream，避免中间 buffer 拷贝
 * 内部执行: stop_perf → get_perf_info → start_perf（重启统计）
 */
void ubsocket_prof_get_extra_info_stream(std::ostream &os);
#endif

#endif // UBS_COMM_UBSOCKET_PROFILING_H
