// engine/core/Log.cpp
// Level filter, default stderr sink and printf formatting for core::Log.
#include <cstdarg>
#include <cstdio>

#ifdef __ANDROID__
#include <android/log.h>  // lower case: the NDK header; Windows hosts ignore case, the Android build machine does not
#endif

#include <core/Log.h>

namespace core
{
namespace
{
constexpr int LOG_LINE_CAPACITY = 1024;

LogLevel g_MinimumLevel = LogLevel::INFO;
LogSink g_Sink = nullptr;
void* g_SinkUserData = nullptr;

void DefaultSink(void*, LogLevel level, const char* message)
{
#ifdef __ANDROID__
    // stderr is not shown by logcat; tag "engine", priorities map one to one.
    constexpr int ANDROID_PRIORITIES[] = { ANDROID_LOG_VERBOSE,
                                           ANDROID_LOG_DEBUG,
                                           ANDROID_LOG_INFO,
                                           ANDROID_LOG_WARN,
                                           ANDROID_LOG_ERROR };
    __android_log_write(ANDROID_PRIORITIES[static_cast<int>(level)], "engine", message);
#else
    std::fprintf(stderr, "[%s] %s\n", LogLevelName(level), message);
#endif
}
}  // namespace

void SetMinimumLogLevel(LogLevel minimum)
{
    g_MinimumLevel = minimum;
}
LogLevel GetMinimumLogLevel()
{
    return g_MinimumLevel;
}

void SetLogSink(LogSink sink, void* userData)
{
    g_Sink = sink;
    g_SinkUserData = userData;
}

const char* LogLevelName(LogLevel level)
{
    switch (level)
    {
        case LogLevel::TRACE:
            return "TRACE";
        case LogLevel::DEBUG:
            return "DEBUG";
        case LogLevel::INFO:
            return "INFO";
        case LogLevel::WARNING:
            return "WARN";
        case LogLevel::ERR:
            return "ERROR";
    }
    return "?";
}

void Log(LogLevel level, const char*, int, const char* format, ...)
{
    if (level < g_MinimumLevel)
    {
        return;
    }
    char line[LOG_LINE_CAPACITY];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    (g_Sink ? g_Sink : DefaultSink)(g_SinkUserData, level, line);
}
}  // namespace core
