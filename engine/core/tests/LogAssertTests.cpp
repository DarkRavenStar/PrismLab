// engine/core/tests/LogAssertTests.cpp
// Log level filtering and sink, assert handler replacement, type sizes.
#include <cstring>

#include <core/Assert.h>
#include <core/Log.h>
#include <doctest/doctest.h>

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
    CHECK(true);
}

TEST_CASE("MarkUnused")
{
    CHECK(MarkUnusedAndReturnValue(7, 9) == 7);
}
