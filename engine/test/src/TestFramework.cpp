// engine/test/src/TestFramework.cpp
// Test list, failure counter and the runner behind RunAllTests.
#include <chrono>
#include <cstdio>
#include <cstring>

#include <test/TestFramework.h>

namespace test
{
namespace
{
TestCase* g_FirstTestCase = nullptr;
TestCase* g_LastTestCase = nullptr;
int g_CurrentTestFailureCount = 0;
}  // namespace

TestCase::TestCase(const char* testName, const char* testFile, TestFunction testFunction)
    : m_Name(testName)
    , m_File(testFile)
    , m_Function(testFunction)
    , m_Next(nullptr)
{
        // Append so tests run in registration order within a file.
    if (g_LastTestCase)
    {
        g_LastTestCase->m_Next = this;
    }
    else
    {
        g_FirstTestCase = this;
    }
    g_LastTestCase = this;
}

void ReportFailure(const char* file, int line, const char* expression, const char* message)
{
    ++g_CurrentTestFailureCount;
    std::printf("  FAIL %s:%d: %s%s%s\n", file, line, expression, message ? " - " : "", message ? message : "");
}

int RunAllTests(int argc, char** argv)
{
    const char* filter = nullptr;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--list") == 0)
        {
            for (const TestCase* testCase = g_FirstTestCase; testCase; testCase = testCase->m_Next)
            {
                std::printf("%s\n", testCase->m_Name);
            }
            return 0;
        }
        filter = argv[i];
    }

    int runCount = 0;
    int failedCount = 0;
    const auto start = std::chrono::steady_clock::now();
    for (const TestCase* testCase = g_FirstTestCase; testCase; testCase = testCase->m_Next)
    {
        if (filter && !std::strstr(testCase->m_Name, filter))
        {
            continue;
        }
        g_CurrentTestFailureCount = 0;
        testCase->m_Function();
        ++runCount;
        if (g_CurrentTestFailureCount != 0)
        {
            ++failedCount;
            std::printf("[FAIL] %s (%d failed checks)\n", testCase->m_Name, g_CurrentTestFailureCount);
        }
    }
    const double elapsedMilliseconds =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("%d tests, %d failed, %.1f ms\n", runCount, failedCount, elapsedMilliseconds);
    return failedCount;
}
}  // namespace test
