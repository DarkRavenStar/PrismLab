// engine/platform/tests/CrashChild.cpp
// A small program that crashes on purpose; tests/CrashHandlerTests.cpp starts it and inspects what it leaves behind.
//   engine_platform_crash_child <output folder> <access|abort|divide|stack|thread|exit>
#include <cstdlib>
#include <cstring>
#include <thread>

#include <platform/CrashHandler.h>

namespace
{
    constexpr int EXIT_BAD_ARGUMENTS = 40;
    constexpr int EXIT_NOT_INSTALLED = 41;
    constexpr int EXIT_DID_NOT_CRASH = 42;
    constexpr int EXIT_CLEAN = 0;
    constexpr u32 RECURSION_BUFFER_BYTES = 1024;

    void CrashWithBadPointer()
    {
        int* volatile target = nullptr;  // volatile so the compiler cannot prove the write away
        *target = 1;
    }

    void CrashWithDivision()
    {
        volatile int dividend = 7;  // a literal 1 here lets GCC compute 1 / x with a comparison, which does not trap
        volatile int divisor = 0;
        volatile int result = dividend / divisor;
        MARK_UNUSED(result);
    }

#if defined(_MSC_VER) && !defined(__clang__)
    __declspec(noinline)
#else
    __attribute__((noinline))
#endif
    u64 RecurseForever(u64 depth)
    {
        volatile u8 buffer[RECURSION_BUFFER_BYTES];
        buffer[depth % RECURSION_BUFFER_BYTES] = 1;

        if (depth == ~0ull)  // keeps compilers from reporting infinite recursion; a stack never lasts this long
        {
            return 0;
        }

        return RecurseForever(depth + 1) + buffer[depth % RECURSION_BUFFER_BYTES];
    }
}  // namespace

int main(int argumentCount, char** arguments)
{
    if (argumentCount != 3)
    {
        return EXIT_BAD_ARGUMENTS;
    }

    platform::CrashHandler handler;
    platform::CrashHandlerDesc desc;
    desc.m_OutputDirectory = arguments[1];
    desc.m_FilePrefix = "crashtest";

    if (platform::InstallCrashHandler(desc, handler) != platform::PlatformStatus::OK)
    {
        return EXIT_NOT_INSTALLED;
    }

    const char* kind = arguments[2];

    if (std::strcmp(kind, "access") == 0)
    {
        CrashWithBadPointer();
    }
    else if (std::strcmp(kind, "abort") == 0)
    {
        std::abort();
    }
    else if (std::strcmp(kind, "divide") == 0)
    {
        CrashWithDivision();
    }
    else if (std::strcmp(kind, "stack") == 0)
    {
        return static_cast<int>(RecurseForever(0));
    }
    else if (std::strcmp(kind, "thread") == 0)
    {
        std::thread worker(
            [&handler]
            {
                platform::RegisterThreadForCrashHandling(handler);
                CrashWithBadPointer();
            }
        );
        worker.join();
    }
    else if (std::strcmp(kind, "exit") == 0)
    {
        platform::UninstallCrashHandler(handler);
        return EXIT_CLEAN;
    }

    return EXIT_DID_NOT_CRASH;
}
