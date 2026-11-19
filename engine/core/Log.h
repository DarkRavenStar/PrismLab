// engine/core/Log.h
// printf-style logging with levels and a replaceable sink; macros CORE_LOG_TRACE .. CORE_LOG_ERROR.
#pragma once

#include <core/BasicTypes.h>

#if defined(__GNUC__) || defined(__clang__)
#define CORE_PRINTF_CHECK(formatIndex, firstArgumentIndex) \
    __attribute__((format(printf, formatIndex, firstArgumentIndex)))
#else
#define CORE_PRINTF_CHECK(formatIndex, firstArgumentIndex)
#endif

namespace core
{
    // ERR instead of ERROR because <windows.h> defines ERROR as a macro.
enum class LogLevel : u8
{
    TRACE,
    DEBUG,
    INFO,
    WARNING,
    ERR,
};

    // Receives each formatted line (no trailing newline). The default sink writes "[LEVEL] message" to stderr.
using LogSink = void (*)(void* userData, LogLevel level, const char* message);

    // The configuration of one log: plain data, so a test or a tool can own its own and read it in the debugger. The CORE_LOG
    // macros write to the process default (DefaultLogContext); code that has a context passed down uses LogTo.
struct LogContext
{
    LogLevel m_MinimumLevel = LogLevel::INFO;
    LogSink m_Sink = nullptr;  // nullptr: the default sink
    void* m_SinkUserData = nullptr;
};

    // The one process-wide context behind CORE_LOG_*, SetMinimumLogLevel and SetLogSink. Set it at startup, not while other
    // threads log.
LogContext& DefaultLogContext();

void SetMinimumLogLevel(LogContext& context, LogLevel minimum);
void SetLogSink(LogContext& context, LogSink sink, void* user);  // nullptr restores the default sink

void SetMinimumLogLevel(LogLevel minimum);  // the default context
LogLevel GetMinimumLogLevel();

    // Replaces the sink of the default context; pass nullptr to restore the default.
void SetLogSink(LogSink sink, void* user);

const char* LogLevelName(LogLevel level);

    // Formats one line and gives it to the context's sink when `level` passes its minimum.
void LogTo(const LogContext& context, LogLevel level, const char* format, ...) CORE_PRINTF_CHECK(3, 4);

void Log(LogLevel level, const char* file, int line, const char* format, ...) CORE_PRINTF_CHECK(4, 5);
}  // namespace core

#define CORE_LOG(level, ...) ::core::Log((level), __FILE__, __LINE__, __VA_ARGS__)
#define CORE_LOG_TRACE(...) CORE_LOG(::core::LogLevel::TRACE, __VA_ARGS__)
#define CORE_LOG_DEBUG(...) CORE_LOG(::core::LogLevel::DEBUG, __VA_ARGS__)
#define CORE_LOG_INFO(...) CORE_LOG(::core::LogLevel::INFO, __VA_ARGS__)
#define CORE_LOG_WARNING(...) CORE_LOG(::core::LogLevel::WARNING, __VA_ARGS__)
#define CORE_LOG_ERROR(...) CORE_LOG(::core::LogLevel::ERR, __VA_ARGS__)
