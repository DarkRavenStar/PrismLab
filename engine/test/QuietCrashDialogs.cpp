// engine/test/QuietCrashDialogs.cpp
// Compiled into every test executable (an INTERFACE source of engine::quiet_crash_dialogs, which engine::test and
// engine::doctest link). A failed assert, abort() or crash then ends the test with an error code and a message on
// stderr, which ctest records, instead of a dialog box that waits for a click: on 2026-11-18 a clang Debug test's
// "Debug Error! abort() has been called" box held the shared machine lock for 7.5 hours.
// Only the Microsoft C runtime opens such boxes; elsewhere this file compiles to nothing.
#if defined(_WIN32) && defined(_MSC_VER)
#include <windows.h>
#include <crtdbg.h>
#include <stdlib.h>

namespace
{
    struct QuietCrashDialogs
    {
        QuietCrashDialogs()
        {
            // No Windows Error Reporting box after a crash and no "insert a disk" box; child processes inherit the mode.
            SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

            // abort() still prints its message and exits with code 3, but does not call Windows Error Reporting.
            _set_abort_behavior(0, _CALL_REPORTFAULT);

            // Debug C runtime asserts, errors and warnings go to stderr and the debugger, not to a message box.
            // In release builds these calls are empty macros.
            _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
            _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
            _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
            _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
            _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
            _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
        }
    };

    // Constructed before main() in every test executable.
    const QuietCrashDialogs installQuietCrashDialogs;
}
#endif
