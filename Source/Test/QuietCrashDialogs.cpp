// Source/Test/QuietCrashDialogs.cpp
// Compiled into every test executable (an INTERFACE source of engine::quiet_crash_dialogs, which engine::doctest links).
//
// Why:
//   - A failed assert, abort() or crash then ends the test with an error code and a message on stderr.
//   - ctest records that message.
//   - Without it, a dialog box waits for a click.
//   - A box such as the Debug C runtime's "Debug Error! abort() has been called" blocks an unattended
//     test run until its timeout.
//
// Platforms:
//   - Every Windows build turns off the system's own boxes.
//   - Only a build against the Microsoft C runtime has the runtime's boxes too.
//   - Elsewhere this file compiles to nothing.

#if defined(_WIN32)
#include <windows.h>
#if defined(_MSC_VER)
#include <crtdbg.h>
#include <stdlib.h>
#endif

namespace
{
	struct QuietCrashDialogs
	{
		QuietCrashDialogs()
		{
			// No Windows Error Reporting box after a crash and no "insert a disk" box; child processes inherit the mode.
			SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

#if defined(_MSC_VER)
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
#endif
		}
	};

	// Constructed before main() in every test executable.
	const QuietCrashDialogs installQuietCrashDialogs;
} // namespace
#endif
