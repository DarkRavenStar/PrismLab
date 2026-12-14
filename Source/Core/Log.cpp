// Source/Core/Log.cpp
// Level filter, default stderr sink and printf formatting for core::Log.
#include <cstdarg>
#include <cstdio>

#ifdef __ANDROID__
#include <android/log.h> // lower case: the NDK header; Windows hosts ignore case, the Android build machine does not
#endif
#ifdef __OHOS__
#include <hilog/log.h>
#endif

#include "Core/Log.h"

namespace
{
	using core::LogContext;
	using core::LogLevel;
	using core::LogLevelName;

	constexpr int LOG_LINE_CAPACITY = 1024;

	// The one process-wide log: CORE_LOG_* takes no context, so a line logged before an application exists (or by the
	// assert handler) needs a log that is already there. Constant-initialised. Code that is passed a context uses LogTo.
	LogContext g_DefaultContext;

	void DefaultSink(void*, LogLevel level, const char* message)
	{
#ifdef __ANDROID__
		// stderr is not shown by logcat; tag "engine", priorities map one to one.
		constexpr int ANDROID_PRIORITIES[] =
		{ ANDROID_LOG_VERBOSE,
											   ANDROID_LOG_DEBUG,
											   ANDROID_LOG_INFO,
											   ANDROID_LOG_WARN,
											   ANDROID_LOG_ERROR };

		__android_log_write(ANDROID_PRIORITIES[static_cast<int>(level)], "engine", message);
#else
		std::fprintf(stderr, "[%s] %s\n", LogLevelName(level), message);
#ifdef __OHOS__
		// An app's stderr is not shown by hilog, so the line goes there too; "%{public}s" keeps it readable.
		constexpr ::LogLevel OHOS_PRIORITIES[] =
		{ ::LOG_DEBUG,
												   ::LOG_DEBUG,
												   ::LOG_INFO,
												   ::LOG_WARN,
												   ::LOG_ERROR };

		constexpr unsigned int OHOS_LOG_DOMAIN = 0x0001;
		const ::LogLevel priority = OHOS_PRIORITIES[static_cast<int>(level)];
		OH_LOG_Print(LOG_APP, priority, OHOS_LOG_DOMAIN, "engine", "%{public}s", message);
#endif
#endif
	}
} // namespace

namespace core
{
	LogContext& DefaultLogContext()
	{
		return g_DefaultContext;
	}

	void SetMinimumLogLevel(LogContext& context, LogLevel minimum)
	{
		context.m_MinimumLevel = minimum;
	}

	void SetLogSink(LogContext& context, LogSink sink, void* userData)
	{
		context.m_Sink = sink;
		context.m_SinkUserData = userData;
	}

	void SetMinimumLogLevel(LogLevel minimum)
	{
		SetMinimumLogLevel(g_DefaultContext, minimum);
	}
	LogLevel GetMinimumLogLevel()
	{
		return g_DefaultContext.m_MinimumLevel;
	}

	void SetLogSink(LogSink sink, void* userData)
	{
		SetLogSink(g_DefaultContext, sink, userData);
	}

	const char* LogLevelName(LogLevel level)
	{
		switch (level)
		{
		case LogLevel::TRACE: return "TRACE";
		case LogLevel::DEBUG: return "DEBUG";
		case LogLevel::INFO: return "INFO";
		case LogLevel::WARNING: return "WARN";
		case LogLevel::ERR: return "ERROR";
		}

		return "?";
	}

	void LogTo(const LogContext& context, LogLevel level, const char* format, ...)
	{
		if (level < context.m_MinimumLevel)
		{
			return;
		}

		char line[LOG_LINE_CAPACITY];
		va_list args;
		va_start(args, format);
		std::vsnprintf(line, sizeof(line), format, args);
		va_end(args);
		(context.m_Sink ? context.m_Sink : DefaultSink)(context.m_SinkUserData, level, line);
	}

	void Log(LogLevel level, const char*, int, const char* format, ...)
	{
		if (level < g_DefaultContext.m_MinimumLevel)
		{
			return;
		}

		char line[LOG_LINE_CAPACITY];
		va_list args;
		va_start(args, format);
		std::vsnprintf(line, sizeof(line), format, args);
		va_end(args);
		(g_DefaultContext.m_Sink ? g_DefaultContext.m_Sink
								 : DefaultSink)(g_DefaultContext.m_SinkUserData, level, line);
	}
} // namespace core
