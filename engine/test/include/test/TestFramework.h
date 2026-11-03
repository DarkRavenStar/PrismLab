// engine/test/include/test/TestFramework.h
// TEST_CASE registry, TEST_CHECK macros and the runner; the exit code of the test executable is the failure count.
#pragma once

#include <core/BasicTypes.h>

namespace test
{
using TestFunction = void (*)();

    // One per TEST_CASE; the constructor links itself into a global list (no allocation, safe at static-init time).
struct TestCase
{
    const char* m_Name;
    const char* m_File;
    TestFunction m_Function;
    TestCase* m_Next;

    TestCase(const char* name, const char* file, TestFunction function);
};

    // Records a failed check against the running test.
void ReportFailure(const char* file, int line, const char* expression, const char* message);

    // Runs registered tests. Arguments: none = all, `--list` prints names, any other argument is a name substring
    // filter. Returns the number of failed tests.
int RunAllTests(int argc, char** argv);
}  // namespace test

#define TEST_CASE(name)                                                                 \
    static void TestBody_##name();                                                      \
    static ::test::TestCase TestCaseInstance_##name(#name, __FILE__, &TestBody_##name); \
    static void TestBody_##name()

// Non-fatal: records the failure and keeps running the test.
#define TEST_CHECK(condition) ((condition) ? (void)0 : ::test::ReportFailure(__FILE__, __LINE__, #condition, nullptr))
#define TEST_CHECK_MESSAGE(condition, message) \
    ((condition) ? (void)0 : ::test::ReportFailure(__FILE__, __LINE__, #condition, (message)))

// Fatal for the current test: records the failure and returns from the test function.
#define TEST_REQUIRE(condition)                                                \
    do                                                                         \
    {                                                                          \
        if (!(condition))                                                      \
        {                                                                      \
            ::test::ReportFailure(__FILE__, __LINE__, #condition, "required"); \
            return;                                                            \
        }                                                                      \
    } while (false)
