// Source/Core/Assert.cpp
// Default assert handler (log, then abort) and the replaceable handler slot.
#include "Core/Assert.h"

#include <cstdlib>

#include "Core/Log.h"

namespace
{
	using core::AssertHandler;

	void DefaultAssertHandler(
		const char* expression,
		const char* message,
		const char* file,
		int line
	)
	{
		CORE_LOG_ERROR
		(
			"%s:%d: assertion failed: %s%s%s",
			file,
			line,
			expression,
			message ? " - " : "",
			message ? message : ""
		);

		std::abort();
	}

	// Process-wide on purpose, not a field of a context: CORE_ASSERT takes no context and has to report during static
	// initialisation and on any thread, before an application has built one. Constant-initialised, so it is valid
	// before any constructor runs. SetAssertHandler is not synchronised: call it while no other thread can assert.
	AssertHandler g_AssertHandler = DefaultAssertHandler;
} // namespace

namespace core
{
	AssertHandler SetAssertHandler(AssertHandler handler)
	{
		AssertHandler previous = g_AssertHandler;
		g_AssertHandler = handler ? handler : DefaultAssertHandler;

		return previous;
	}

	void ReportAssertFailure(
		const char* expression,
		const char* message,
		const char* file,
		int line
	)
	{
		g_AssertHandler(expression, message, file, line);
	}
} // namespace core
