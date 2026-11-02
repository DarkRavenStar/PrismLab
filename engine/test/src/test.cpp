// engine/test/src/test.cpp
// Test list, failure counter and the runner behind RunAllTests.
#include <chrono>
#include <cstdio>
#include <cstring>

#include <test/test.h>

namespace test
{
namespace
{
TestCase* g_Head = nullptr;
TestCase* g_Tail = nullptr;
int g_FailuresInCurrentTest = 0;
}  // namespace

TestCase::TestCase(const char* testName, const char* testFile, TestFunction testFunction)
    : name(testName)
    , file(testFile)
    , function(testFunction)
    , next(nullptr)
{
        // Append so tests run in registration order within a file.
    if (g_Tail)
    {
        g_Tail->next = this;
    }
    else
    {
        g_Head = this;
    }
    g_Tail = this;
}

void ReportFailure(const char* file, int line, const char* expression, const char* message)
{
    ++g_FailuresInCurrentTest;
    std::printf("  FAIL %s:%d: %s%s%s\n", file, line, expression, message ? " - " : "", message ? message : "");
}

int RunAllTests(int argc, char** argv)
{
    const char* filter = nullptr;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--list") == 0)
        {
            for (const TestCase* testCase = g_Head; testCase; testCase = testCase->next)
            {
                std::printf("%s\n", testCase->name);
            }
            return 0;
        }
        filter = argv[i];
    }

    int run = 0;
    int failed = 0;
    const auto start = std::chrono::steady_clock::now();
    for (const TestCase* testCase = g_Head; testCase; testCase = testCase->next)
    {
        if (filter && !std::strstr(testCase->name, filter))
        {
            continue;
        }
        g_FailuresInCurrentTest = 0;
        testCase->function();
        ++run;
        if (g_FailuresInCurrentTest != 0)
        {
            ++failed;
            std::printf("[FAIL] %s (%d failed checks)\n", testCase->name, g_FailuresInCurrentTest);
        }
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("%d tests, %d failed, %.1f ms\n", run, failed, ms);
    return failed;
}
}  // namespace test
