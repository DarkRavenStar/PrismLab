// engine/core/include/core/log.h
// printf-style logging with levels and a replaceable sink; macros CORE_LOG_TRACE .. CORE_LOG_ERROR.
#pragma once

#include <core/types.h>

#if defined(__GNUC__) || defined(__clang__)
#define CORE_PRINTF_CHECK(formatIndex, firstArg) __attribute__((format(printf, formatIndex, firstArg)))
#else
#define CORE_PRINTF_CHECK(formatIndex, firstArg)
#endif

namespace core
{
    // ERR instead of ERROR because <windows.h> defines ERROR as a macro.
enum class LogLevel : u8
{
    TRACE,
    DEBUG,
    INFO,
    WARN,
    ERR,
};

    // Receives each formatted line (no trailing newline). The default sink writes "[LEVEL] message" to stderr.
using LogSink = void (*)(void* user, LogLevel level, const char* message);

void SetLogLevel(LogLevel minimum);
LogLevel GetLogLevel();

    // Replaces the sink; pass nullptr to restore the default. Set at startup, not while other threads log.
void SetLogSink(LogSink sink, void* user);

const char* LogLevelName(LogLevel level);

void Log(LogLevel level, const char* file, int line, const char* format, ...) CORE_PRINTF_CHECK(4, 5);
}  // namespace core

#define CORE_LOG(level, ...) ::core::Log((level), __FILE__, __LINE__, __VA_ARGS__)
#define CORE_LOG_TRACE(...) CORE_LOG(::core::LogLevel::TRACE, __VA_ARGS__)
#define CORE_LOG_DEBUG(...) CORE_LOG(::core::LogLevel::DEBUG, __VA_ARGS__)
#define CORE_LOG_INFO(...) CORE_LOG(::core::LogLevel::INFO, __VA_ARGS__)
#define CORE_LOG_WARN(...) CORE_LOG(::core::LogLevel::WARN, __VA_ARGS__)
#define CORE_LOG_ERROR(...) CORE_LOG(::core::LogLevel::ERR, __VA_ARGS__)
