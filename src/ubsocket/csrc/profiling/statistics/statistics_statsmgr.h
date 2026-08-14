/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#ifndef STATISTICS_STATSMGR_H
#define STATISTICS_STATSMGR_H

#include <array>
#include <atomic>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>

#include "cli_message.h"
#include "common/ubsocket_logger.h"
#include "under_api/umq_api.h"


namespace Statistics {
class Recorder {
public:
    const static uint32_t NAME_WIDTH_MAX = 30;
    const static uint32_t FIELD_WIDTH_MAX = 21;
    const static uint32_t FD_WIDTH_MAX = 10;
    const static uint32_t DEFAULT_PRECISION = 3;
    const static uint32_t TOTAL_PRECISION = 7;

    /*
     * Recorder 不再持有名字副本：统计项名字是编译期静态表（GetStatsStr），
     * 每个 socket 的 Recorder 各存一份 std::string 纯属浪费（每链路 16~32B + 超过
     * SSO 的名字还会额外堆分配）。打印时由调用方传入名字。
     */
    Recorder() = default;

    /*
     * Recorder 收敛为单一累加计数器：原 Welford 统计字段（m_mean/m_m2/m_max/m_min）
     * 与其读取接口（GetMean/GetVar/GetStd/GetCV）全仓无任何调用者，Update 亦从未
     * 更新过它们（仅累加 m_cnt），属死数据。删除后每槽位 32B -> 8B，
     * 每链路统计内联占用 264B -> ~72B。
     */
    ALWAYS_INLINE void Update(uint32_t input)
    {
        m_cnt += input;
    }

    uint64_t GetCnt()
    {
        return m_cnt;
    }

    void Reset()
    {
        m_cnt = 0;
    }

    void GetInfo(int fd, const char *name, std::ostringstream &oss)
    {
        if (m_cnt == 0) {
            /* Nothing has been accumulated for this variable, output a '-' directly. */
            oss << std::left << std::setw(FD_WIDTH_MAX) << std::to_string(fd) << std::setw(NAME_WIDTH_MAX) << name
                << std::setw(FIELD_WIDTH_MAX) << "-" << std::endl;
            return;
        }

        oss << std::left << std::setw(FD_WIDTH_MAX) << std::to_string(fd) << std::setw(NAME_WIDTH_MAX) << name
            << std::setw(FIELD_WIDTH_MAX) << m_cnt << std::endl;
    }

    static void GetTitle(std::ostringstream &oss)
    {
        oss << std::left << std::setw(FD_WIDTH_MAX) << "fd" << std::setw(NAME_WIDTH_MAX) << "type"
            << std::setw(FIELD_WIDTH_MAX) << "total" << std::endl;
    }

    static void FillEmptyForm(std::ostringstream &oss)
    {
        static std::once_flag once_flag;
        std::call_once(once_flag, []() {
            std::ostringstream title_oss;
            GetTitle(title_oss);
            m_title_len = title_oss.str().length();
        });

        /* Here, the use if length rather than content comparison is to enhance the efficiency of the comparsion,
         * with the caller ensuring that the content does not deviate from expectations. */
        if (oss.str().length() != m_title_len) {
            return;
        }

        oss << std::left << std::setw(FD_WIDTH_MAX) << "-" << std::setw(NAME_WIDTH_MAX) << "-"
            << std::setw(FIELD_WIDTH_MAX) << "-" << std::setw(FIELD_WIDTH_MAX) << "-" << std::setw(FIELD_WIDTH_MAX)
            << "-" << std::setw(FIELD_WIDTH_MAX) << "-" << std::setw(FIELD_WIDTH_MAX) << "-" << std::endl;
    }

private:
    uint64_t m_cnt = 0;
    static uint32_t m_title_len;
};
class StatsMgr {
public:
    enum trace_stats_type
    {
        CONN_COUNT,
        ACTIVE_OPEN_COUNT,
        RX_PACKET_COUNT,
        TX_PACKET_COUNT,
        RX_BYTE_COUNT,
        TX_BYTE_COUNT,
        TX_ERROR_PACKET_COUNT,
        TX_LOST_PACKET_COUNT,

        TRACE_STATE_TYPE_MAX
    };

    StatsMgr()
    {
        InitStatsMgr();
    }
    ~StatsMgr() = default;

    bool InitStatsMgr()
    {
        /*
         * 统计槽为定长内联数组，构造零堆分配（原实现按链路 emplace 16 个 Recorder：
         * 构造函数与 SocketBase 构造函数各初始化一次，vector 无 reserve 倍增至
         * capacity 16，每链路 _M_realloc_insert 常驻 1KB + 5 次扩容搬移）。
         * 方法保留且幂等，兼容既有调用点。
         */
        m_stats_enable = true;
        return true;
    }

    inline static std::atomic<uint64_t> mConnCount{0};
    inline static std::atomic<uint64_t> mActiveConnCount{0};
    inline static std::atomic<uint64_t> mReTxCount{0};
    inline static std::atomic<uint64_t> mRxPacketCount{0};
    inline static std::atomic<uint64_t> mTxPacketCount{0};
    inline static std::atomic<uint64_t> mRxByteCount{0};
    inline static std::atomic<uint64_t> mTxByteCount{0};
    inline static std::atomic<uint64_t> mTxErrorPacketCount{0};
    inline static std::atomic<uint64_t> mTxLostPacketCount{0};
    inline static std::mutex gTpPerfSeqMutex;

    static uint64_t GetConnCount()
    {
        return mConnCount.load(std::memory_order_relaxed);
    }

    static uint64_t GetActiveConnCount()
    {
        return mActiveConnCount.load(std::memory_order_relaxed);
    }

    static uint64_t GetReTxCount()
    {
        return mReTxCount.load(std::memory_order_relaxed);
    }

    static ALWAYS_INLINE void OutputAllStats(std::ostringstream &oss, uint32_t pid)
    {
        constexpr int timeBufSize = 32;
        time_t now = time(nullptr);
        char timeBuf[timeBufSize];
        struct tm timeInfo;
        if (localtime_r(&now, &timeInfo) != nullptr) {
            std::strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%d %H:%M:%S", &timeInfo);
        } else {
            timeBuf[0] = '\0';
            UBS_VLOG_ERR("Failed to create timeStamp.\n");
        }

        oss << "{"
            << "\"timeStamp\":\"" << timeBuf << "\","
            << "\"pid\":\"" << pid << "\","
            << "\"trafficRecords\":{";

        oss << "\""
            << "totalConnections"
            << "\":" << mConnCount.load() << ",";
        oss << "\""
            << "activeConnections"
            << "\":" << mActiveConnCount.load() << ",";
        oss << "\""
            << "reTxCount"
            << "\":" << mReTxCount.load() << ",";
        oss << "\""
            << "sendPackets"
            << "\":" << mTxPacketCount.load() << ",";
        oss << "\""
            << "receivePackets"
            << "\":" << mRxPacketCount.load() << ",";
        oss << "\""
            << "sendBytes"
            << "\":" << mTxByteCount.load() << ",";
        oss << "\""
            << "receiveBytes"
            << "\":" << mRxByteCount.load() << ",";
        oss << "\""
            << "errorPackets"
            << "\":" << mTxErrorPacketCount.load() << ",";
        oss << "\""
            << "lostPackets"
            << "\":" << mTxLostPacketCount.load() << "";

        oss << "}"
            << "}";
    }

    static void UpdateReTxCount(umq_trans_mode_t umq_trans_mode);

    // data plane interface, caller ensure input validation
    ALWAYS_INLINE void UpdateTraceStats(enum trace_stats_type type, uint32_t value)
    {
        if (!m_stats_enable) {
            return;
        }

        switch (type) {
            case CONN_COUNT:
                mConnCount.fetch_add(value, std::memory_order_relaxed);
                break;

            case ACTIVE_OPEN_COUNT:
                mActiveConnCount.fetch_add(value, std::memory_order_relaxed);
                break;

            case RX_PACKET_COUNT:
                mRxPacketCount.fetch_add(value, std::memory_order_relaxed);
                m_recorder_vec[type].Update(value);
                break;

            case TX_PACKET_COUNT:
                mTxPacketCount.fetch_add(value, std::memory_order_relaxed);
                m_recorder_vec[type].Update(value);
                break;

            case RX_BYTE_COUNT:
                mRxByteCount.fetch_add(value, std::memory_order_relaxed);
                m_recorder_vec[type].Update(value);
                break;

            case TX_BYTE_COUNT:
                mTxByteCount.fetch_add(value, std::memory_order_relaxed);
                m_recorder_vec[type].Update(value);
                break;

            case TX_ERROR_PACKET_COUNT:
                mTxErrorPacketCount.fetch_add(value, std::memory_order_relaxed);
                m_recorder_vec[type].Update(value);
                break;

            case TX_LOST_PACKET_COUNT:
                mTxLostPacketCount.fetch_add(value, std::memory_order_relaxed);
                m_recorder_vec[type].Update(value);
                break;

            default:
                break;
        }
    }

    static ALWAYS_INLINE void SubMConnCount()
    {
        if (mConnCount.load() >= 1) {
            mConnCount.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    static ALWAYS_INLINE void SubMActiveConnCount()
    {
        if (mActiveConnCount.load() >= 1) {
            mActiveConnCount.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    void OutputStats(int fd, std::ostringstream &oss)
    {
        if (!m_stats_enable) {
            return;
        }

        for (int i = 0; i < TRACE_STATE_TYPE_MAX; ++i) {
            m_recorder_vec[i].GetInfo(fd, GetStatsStr(static_cast<enum trace_stats_type>(i)), oss);
        }
    }

    const char *GetStatsStr(enum trace_stats_type type)
    {
        const static char *state_type_str[TRACE_STATE_TYPE_MAX] = {
            "totalConnections", "activeConnections", "sendPackets",  "receivePackets",
            "sendBytes",        "receiveBytes",      "errorPackets", "lostPackets",
        };

        return state_type_str[type];
    }

    void GetSocketCLIData(Statistics::CLISocketData *data)
    {
        if (!m_stats_enable || data == nullptr) {
            return;
        }
        data->sendPackets = m_recorder_vec[TX_PACKET_COUNT].GetCnt();
        data->recvPackets = m_recorder_vec[RX_PACKET_COUNT].GetCnt();
        data->sendBytes = m_recorder_vec[TX_BYTE_COUNT].GetCnt();
        data->recvBytes = m_recorder_vec[RX_BYTE_COUNT].GetCnt();
        data->errorPackets = m_recorder_vec[TX_ERROR_PACKET_COUNT].GetCnt();
        data->lostPackets = m_recorder_vec[TX_LOST_PACKET_COUNT].GetCnt();
    }

protected:
    /* 定长内联统计槽：随 Socket 对象一次分配，无独立堆内存，名字打印时查静态表 */
    std::array<Statistics::Recorder, TRACE_STATE_TYPE_MAX> m_recorder_vec = {};
    bool m_stats_enable = false;
};
} // namespace Statistics

#endif