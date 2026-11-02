// engine/core/tests/log_assert_tests.cpp
// Log level filtering and sink, assert handler replacement, type sizes.
#include <cstring>

#include <core/assert.h>
#include <core/log.h>
#include <doctest/doctest.h>

using namespace core;

namespace
{
// Compiles only without -Wunused-parameter / -Wunused-variable errors (warnings are errors in every preset).
u32 UnusedMarked(u32 value, u32 spare)
{
    MARK_UNUSED(spare);
    const u32 local = 3;
    MARK_UNUSED(local);
    return value;
}

struct Captured
{
    int lines = 0;
    LogLevel lastLevel = LogLevel::TRACE;
    char lastText[128] = {};
};

void CaptureSink(void* user, LogLevel level, const char* message)
{
    Captured* captured = static_cast<Captured*>(user);
    ++captured->lines;
    captured->lastLevel = level;
    std::strncpy(captured->lastText, message, sizeof(captured->lastText) - 1);
}

int g_AssertCount = 0;

void CountingHandler(const char*, const char*, const char*, int)
{
    ++g_AssertCount;
}
}  // namespace

TEST_CASE("LogFiltersByLevelAndFormats")
{
    Captured captured;
    const LogLevel previous = GetLogLevel();
    SetLogSink(CaptureSink, &captured);
    SetLogLevel(LogLevel::WARN);
    CORE_LOG_INFO("hidden %d", 1);
    CHECK(captured.lines == 0);
    CORE_LOG_ERROR("value=%d name=%s", 42, "x");
    CHECK((captured.lines == 1 && captured.lastLevel == LogLevel::ERR));
    CHECK(std::strcmp(captured.lastText, "value=42 name=x") == 0);
    SetLogLevel(previous);
    SetLogSink(nullptr, nullptr);
}

TEST_CASE("AssertUsesReplaceableHandler")
{
    g_AssertCount = 0;
    const AssertHandler previous = SetAssertHandler(CountingHandler);
    CORE_ASSERT(1 == 2);
    CORE_ASSERT_MSG(false, "message");
    CORE_ASSERT(1 == 1);
    SetAssertHandler(previous);
#if CORE_ASSERTS_ENABLED
    CHECK(g_AssertCount == 2);
#else
    CHECK(g_AssertCount == 0);  // asserts compiled out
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
    CHECK(UnusedMarked(7, 9) == 7);
}
