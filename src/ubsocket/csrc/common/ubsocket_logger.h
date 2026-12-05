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
#ifndef UBS_COMM_UBSOCKET_LOGGER_H
#define UBS_COMM_UBSOCKET_LOGGER_H

#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>

#include "ubsocket_defines.h"

// #define UBS_LOG_TRACE_ENABLED

namespace ock {
namespace ubs {

using ExternalLog = void (*)(int level, const char *msg, const char *filename, int line);

enum LogLevel {
    LEVEL_DEBUG = 0,
    LEVEL_INFO,
    LEVEL_NOTICE,
    LEVEL_WARN,
    LEVEL_ERR,

    LEVEL_COUNT
};

class Logger {
public:
    static Logger &Instance()
    {
        static Logger logger;
        return logger;
    }

public:
    Logger() = default;
    ~Logger()
    {
        /*
         * 最后兜底地解除宿主日志钩子：第三方库（例如 liburma）可能仍会在自己的终结器中输出日志，
         * 而该终结器可能在此析构函数之后运行。若将此类日志转发给已经关闭的宿主日志记录器
         * （例如调用 ShutdownGoogleLogging() 之后的 glog），会导致中止。
         * mLogFunc 是 std::atomic，保证这次清零不会被编译器当作死存储删除。
         */
        mLogFunc.store(nullptr, std::memory_order_release);
    }

    void SetLogLevel(int level) noexcept;
    int GetLogLevel() const noexcept;

    void SetExternalLogFunction(ExternalLog func);

    void Log(int level, const std::ostringstream &oss, const char *filename, int line) const noexcept;
    void Logv(int level, const char *filename, int line, const char *func, const char *format, ...) const noexcept
    {
        std::ostringstream oss;
        oss << "[UBSOCKET " << func << "] ";
        char buffer[1024L];

        va_list va;
        va_start(va, format);
        const int len = std::vsnprintf(buffer, sizeof(buffer), format, va);
        va_end(va);

        if (UNLIKELY(len < 0)) {
            oss << "Invalid log format.";
        } else {
            oss << buffer;
        }

        Log(level, oss, filename, line);
    }

    Logger(const Logger &) = delete;
    Logger &operator=(const Logger &) = delete;
    Logger(Logger &&) = delete;
    Logger &operator=(Logger &&) = delete;

private:
    void LogDefault(int level, const std::string &msg, const char *filename, int line) const noexcept;

private:
    LogLevel logLevel = LEVEL_INFO;
    std::atomic<ExternalLog> mLogFunc{nullptr};
};

#ifndef UBS_LOG_LINE
#define UBS_LOG_LINE __LINE__
#endif

#ifndef UBS_LOG_FILENAME
#define UBS_LOG_FILENAME (strrchr(__FILE__, '/') ? strrchr(__FILE__, '/') + 1 : __FILE__)
#endif

#define PID_TID " " << getpid() << ":" << syscall(SYS_gettid)

ALWAYS_INLINE int Logger::GetLogLevel() const noexcept
{
    return logLevel;
}

ALWAYS_INLINE void Logger::SetLogLevel(int level) noexcept
{
    if (level >= LEVEL_COUNT || level < LEVEL_DEBUG) {
        std::cout << "Invalid setting level." << std::endl;
        return;
    }

    logLevel = static_cast<LogLevel>(level);
}

ALWAYS_INLINE void Logger::SetExternalLogFunction(ExternalLog func)
{
    mLogFunc.store(func, std::memory_order_release);
}

ALWAYS_INLINE void Logger::LogDefault(int level, const std::string &msg, const char *filename, int line) const noexcept
{
    static const char *levelStr[] = {"D", "I", "N", "W", "E"};

    struct timeval tv{};
    char strTime[24L];

    int ret = gettimeofday(&tv, nullptr);
    if (ret != 0) {
        std::cout << "Fail to get the current system time, " << ret << std::endl;
    }

    time_t timeStamp = tv.tv_sec;
    struct tm localTime{};
    struct tm *resultTime = localtime_r(&timeStamp, &localTime);
    if ((resultTime != nullptr) && (strftime(strTime, sizeof strTime, "%Y%m%d %H:%M:%S.", resultTime) != 0)) {
        std::cout << levelStr[level] << strTime << tv.tv_usec << PID_TID << " " << filename << ":" << line << "] "
                  << msg << '\n';
    } else {
        std::cout << "get time failed\n";
    }
}

ALWAYS_INLINE void Logger::Log(int level, const std::ostringstream &oss, const char *filename, int line) const noexcept
{
    ExternalLog func = mLogFunc.load(std::memory_order_acquire);
    if (func != nullptr) {
        func(level, oss.str().c_str(), filename, line);
    } else {
        LogDefault(level, oss.str(), filename, line);
    }
}

} // namespace ubs
} // namespace ock

#define UBS_LOG(level, __format, ...)                                                                        \
    do {                                                                                                     \
        if ((level) >= (ock::ubs::Logger::Instance().GetLogLevel())) {                                       \
            ock::ubs::Logger::Instance().Logv(level, UBS_LOG_FILENAME, UBS_LOG_LINE, __FUNCTION__, __format, \
                                              ##__VA_ARGS__);                                                \
        }                                                                                                    \
    } while (0)

#define UBS_LOG_STREAM(level, ARGS)                                                       \
    do {                                                                                  \
        if ((level) >= (ock::ubs::Logger::Instance().GetLogLevel())) {                    \
            std::ostringstream oss;                                                       \
            oss << "[UBSOCKET " << __FUNCTION__ << "] " << ARGS;                          \
            ock::ubs::Logger::Instance().Log(level, oss, UBS_LOG_FILENAME, UBS_LOG_LINE); \
        }                                                                                 \
    } while (0)

#define UBS_LOG_STREAM_RAW(level, ARGS)                                                   \
    do {                                                                                  \
        if ((level) >= (ock::ubs::Logger::Instance().GetLogLevel())) {                    \
            std::ostringstream oss;                                                       \
            oss << ARGS;                                                                  \
            ock::ubs::Logger::Instance().Log(level, oss, UBS_LOG_FILENAME, UBS_LOG_LINE); \
        }                                                                                 \
    } while (0)

#define UBS_LOG_STREAM_EXT_RAW(level, file, func, ln, ARGS)            \
    do {                                                               \
        if ((level) >= (ock::ubs::Logger::Instance().GetLogLevel())) { \
            std::ostringstream oss;                                    \
            oss << "[" << func << "] " << ARGS;                        \
            ock::ubs::Logger::Instance().Log(level, oss, file, ln);    \
        }                                                              \
    } while (0)

/* 限频日志：每个调用点（源码行）专属的静态原子 gate，interval_ns 内最多打一条，
 * 防止高频触发路径刷屏。利用 __LINE__ 拼接出当前行专属的静态原子变量，互不干扰，
 * 调用方无需自备 gate 变量（隐式限频）；使用处须可见 ubsocket_get_timeNs()
 * （profiling/ubsocket_prof.h）。 */
#define UBS_VLOG_CONCAT_IMPL(x, y) x##y
#define UBS_VLOG_CONCAT(x, y) UBS_VLOG_CONCAT_IMPL(x, y)

#define UBS_VLOG_LEVEL_EVERY_NSEC_IMPL(level, __interval_ns, __format, ...)                                     \
    do {                                                                                                       \
        if ((level) >= (ock::ubs::Logger::Instance().GetLogLevel())) {                                         \
            /* 利用 __LINE__ 拼接出当前行专属的静态原子变量，互不干扰 */                                        \
            static std::atomic<uint64_t> UBS_VLOG_CONCAT(_ubs_vlog_everyns_, UBS_LOG_LINE){0};                        \
            const uint64_t _ubs_vlog_now_ns = ubsocket_get_timeNs();                                           \
            uint64_t _ubs_vlog_last_ns =                                                                        \
                UBS_VLOG_CONCAT(_ubs_vlog_everyns_, UBS_LOG_LINE).load(std::memory_order_relaxed);                    \
            if (_ubs_vlog_now_ns - _ubs_vlog_last_ns >= (__interval_ns) &&                                     \
                UBS_VLOG_CONCAT(_ubs_vlog_everyns_, UBS_LOG_LINE)                                                      \
                    .compare_exchange_strong(_ubs_vlog_last_ns, _ubs_vlog_now_ns, std::memory_order_relaxed)) { \
                ock::ubs::Logger::Instance().Logv(level, UBS_LOG_FILENAME, UBS_LOG_LINE, __FUNCTION__,         \
                                                  __format, ##__VA_ARGS__);                                     \
            }                                                                                                  \
        }                                                                                                      \
    } while (0)

#define UBS_VLOG_ERR_EVERY_NSEC(__interval_ns, __format, ...)    \
    UBS_VLOG_LEVEL_EVERY_NSEC_IMPL(ock::ubs::LEVEL_ERR, __interval_ns, __format, ##__VA_ARGS__)
#define UBS_VLOG_WARN_EVERY_NSEC(__interval_ns, __format, ...)   \
    UBS_VLOG_LEVEL_EVERY_NSEC_IMPL(ock::ubs::LEVEL_WARN, __interval_ns, __format, ##__VA_ARGS__)
#define UBS_VLOG_INFO_EVERY_NSEC(__interval_ns, __format, ...)   \
    UBS_VLOG_LEVEL_EVERY_NSEC_IMPL(ock::ubs::LEVEL_INFO, __interval_ns, __format, ##__VA_ARGS__)
#define UBS_VLOG_DEBUG_EVERY_NSEC(__interval_ns, __format, ...)  \
    UBS_VLOG_LEVEL_EVERY_NSEC_IMPL(ock::ubs::LEVEL_DEBUG, __interval_ns, __format, ##__VA_ARGS__)

#define UBS_VLOG_ERR_EVERY_SECOND(__format, ...)   UBS_VLOG_ERR_EVERY_NSEC(1000000000ULL, __format, ##__VA_ARGS__)
#define UBS_VLOG_WARN_EVERY_SECOND(__format, ...)  UBS_VLOG_WARN_EVERY_NSEC(1000000000ULL, __format, ##__VA_ARGS__)
#define UBS_VLOG_INFO_EVERY_SECOND(__format, ...)  UBS_VLOG_INFO_EVERY_NSEC(1000000000ULL, __format, ##__VA_ARGS__)
#define UBS_VLOG_DEBUG_EVERY_SECOND(__format, ...) UBS_VLOG_DEBUG_EVERY_NSEC(1000000000ULL, __format, ##__VA_ARGS__)

#define UBS_VLOG_ERR_EVERY_MINUTE(__format, ...)   UBS_VLOG_ERR_EVERY_NSEC(60000000000ULL, __format, ##__VA_ARGS__)
#define UBS_VLOG_WARN_EVERY_MINUTE(__format, ...)  UBS_VLOG_WARN_EVERY_NSEC(60000000000ULL, __format, ##__VA_ARGS__)
#define UBS_VLOG_INFO_EVERY_MINUTE(__format, ...)  UBS_VLOG_INFO_EVERY_NSEC(60000000000ULL, __format, ##__VA_ARGS__)
#define UBS_VLOG_DEBUG_EVERY_MINUTE(__format, ...) UBS_VLOG_DEBUG_EVERY_NSEC(60000000000ULL, __format, ##__VA_ARGS__)

#define UBS_VLOG_ERR(__format, ...) UBS_LOG(ock::ubs::LEVEL_ERR, __format, ##__VA_ARGS__)
#define UBS_VLOG_WARN(__format, ...) UBS_LOG(ock::ubs::LEVEL_WARN, __format, ##__VA_ARGS__)
#define UBS_VLOG_NOTICE(__format, ...) UBS_LOG(ock::ubs::LEVEL_NOTICE, __format, ##__VA_ARGS__)
#define UBS_VLOG_INFO(__format, ...) UBS_LOG(ock::ubs::LEVEL_INFO, __format, ##__VA_ARGS__)
#define UBS_VLOG_DEBUG(__format, ...) UBS_LOG(ock::ubs::LEVEL_DEBUG, __format, ##__VA_ARGS__)

#define UBS_SLOG_ERR(ARGS) UBS_LOG_STREAM(ock::ubs::LEVEL_ERR, ARGS)
#define UBS_SLOG_WARN(ARGS) UBS_LOG_STREAM(ock::ubs::LEVEL_WARN, ARGS)
#define UBS_SLOG_NOTICE(ARGS) UBS_LOG_STREAM(ock::ubs::LEVEL_NOTICE, ARGS)
#define UBS_SLOG_INFO(ARGS) UBS_LOG_STREAM(ock::ubs::LEVEL_INFO, ARGS)
#define UBS_SLOG_DEBUG(ARGS) UBS_LOG_STREAM(ock::ubs::LEVEL_DEBUG, ARGS)

#ifdef UBS_LOG_TRACE_ENABLED
#define UBS_VLOG_TRACE(__format, ...) UBS_LOG(ock::ubs::LEVEL_INFO, "[TRACE] " __format, ##__VA_ARGS__)
#define UBS_SLOG_TRACE(ARGS) UBS_LOG_STREAM(ock::ubs::LEVEL_INFO, "[TRACE] " << ARGS)
#else
#define UBS_VLOG_TRACE(__format, ...)
#define UBS_SLOG_TRACE(ARGS)
#endif

#define UBS_ASSERT(CONDITION)                      \
    do {                                           \
        if (UNLIKELY(!(CONDITION))) {              \
            UBS_SLOG_ERR("Assert " << #CONDITION); \
        }                                          \
    } while (0)

#define UBS_ASSERT_RETURN(CONDITION, RETURN_VALUE) \
    do {                                           \
        if (UNLIKELY(!(CONDITION))) {              \
            UBS_SLOG_ERR("Assert " << #CONDITION); \
            return RETURN_VALUE;                   \
        }                                          \
    } while (0)

#define UBS_ASSERT_MSG_RETURN(CONDITION, RETURN_VALUE, MSG) \
    do {                                                    \
        if (UNLIKELY(!(CONDITION))) {                       \
            UBS_SLOG_ERR(MSG);                              \
            return RETURN_VALUE;                            \
        }                                                   \
    } while (0)

#endif // UBS_COMM_UBSOCKET_LOGGER_H
