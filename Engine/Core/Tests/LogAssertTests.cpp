// Engine/Core/Tests/LogAssertTests.cpp
// Log level filtering and sink, assert handler replacement, type sizes.
#include <cstring>
#include <limits>

#include "doctest/doctest.h"

#include "Core/Assert.h"
#include "Core/Log.h"

using namespace core;

namespace
{
// Compiles only without -Wunused-parameter / -Wunused-variable errors (warnings are errors in every preset).
u32 MarkUnusedAndReturnValue(u32 value, u32 spare)
{
    MARK_UNUSED(spare);
    const u32 local = 3;
    MARK_UNUSED(local);
    return value;
}

struct CapturedLog
{
    int m_LineCount = 0;
    LogLevel m_LastLevel = LogLevel::TRACE;
    char m_LastText[128] = {};
};

void CaptureSink(void* userData, LogLevel level, const char* message)
{
    CapturedLog* captured = static_cast<CapturedLog*>(userData);
    ++captured->m_LineCount;
    captured->m_LastLevel = level;
    std::strncpy(captured->m_LastText, message, sizeof(captured->m_LastText) - 1);
}

int g_FailedAssertCount = 0;

void CountingHandler(const char*, const char*, const char*, int)
{
    ++g_FailedAssertCount;
}
}  // namespace

TEST_CASE("LogFiltersByLevelAndFormats")
{
    CapturedLog captured;
    const LogLevel previous = GetMinimumLogLevel();
    SetLogSink(CaptureSink, &captured);
    SetMinimumLogLevel(LogLevel::WARNING);
    CORE_LOG_INFO("hidden %d", 1);
    CHECK(captured.m_LineCount == 0);
    CORE_LOG_ERROR("value=%d name=%s", 42, "x");
    CHECK((captured.m_LineCount == 1 && captured.m_LastLevel == LogLevel::ERR));
    CHECK(std::strcmp(captured.m_LastText, "value=42 name=x") == 0);
    SetMinimumLogLevel(previous);
    SetLogSink(nullptr, nullptr);
}

TEST_CASE("AssertUsesReplaceableHandler")
{
    g_FailedAssertCount = 0;
    const AssertHandler previous = SetAssertHandler(CountingHandler);
    CORE_ASSERT(1 == 2);
    CORE_ASSERT_MESSAGE(false, "message");
    CORE_ASSERT(1 == 1);
    SetAssertHandler(previous);
#if CORE_ASSERTS_ENABLED
    CHECK(g_FailedAssertCount == 2);
#else
    CHECK(g_FailedAssertCount == 0);  // asserts compiled out
#endif
}

TEST_CASE("TypeAliasSizes")
{
    static_assert(sizeof(u8) == 1 && sizeof(u16) == 2 && sizeof(u32) == 4 && sizeof(u64) == 8);
    static_assert(sizeof(i8) == 1 && sizeof(i16) == 2 && sizeof(i32) == 4 && sizeof(i64) == 8);
    static_assert(sizeof(f32) == 4 && sizeof(f64) == 8);
    // The sizes above are compile-time facts; these check the value ranges the aliases are used for (a placeholder CHECK(true) proved nothing).
    CHECK(std::numeric_limits<u8>::max() == 255u);
    CHECK(std::numeric_limits<i8>::min() == -128);
    CHECK(std::numeric_limits<u32>::max() == 4294967295u);
    CHECK(std::numeric_limits<i64>::min() == -9223372036854775807ll - 1);
    CHECK(std::numeric_limits<f32>::is_iec559);
}

TEST_CASE("MarkUnused")
{
    CHECK(MarkUnusedAndReturnValue(7, 9) == 7);
}

TEST_CASE("LogContextsFilterAndDeliverIndependently")
{
    CapturedLog quiet;
    CapturedLog loud;
    LogContext quietContext{ .m_MinimumLevel = LogLevel::ERR, .m_Sink = CaptureSink, .m_SinkUserData = &quiet };
    LogContext loudContext{ .m_MinimumLevel = LogLevel::TRACE, .m_Sink = CaptureSink, .m_SinkUserData = &loud };
    LogTo(quietContext, LogLevel::INFO, "info %d", 1);
    LogTo(loudContext, LogLevel::INFO, "info %d", 1);
    LogTo(quietContext, LogLevel::ERR, "error");
    CHECK(quiet.m_LineCount == 1);
    CHECK(loud.m_LineCount == 1);
    CHECK(std::strcmp(loud.m_LastText, "info 1") == 0);
    SetMinimumLogLevel(quietContext, LogLevel::TRACE);
    LogTo(quietContext, LogLevel::TRACE, "now visible");
    CHECK(quiet.m_LineCount == 2);
    // The process default is a context too, and the macros write to it.
    CHECK(&DefaultLogContext() != &quietContext);
    CHECK(GetMinimumLogLevel() == DefaultLogContext().m_MinimumLevel);
}
