// Source/Core/Assert.h
// CORE_ASSERT: checks that are on in debug builds, off (not evaluated) when NDEBUG; failures reach a replaceable handler.

#pragma once

#ifndef CORE_ASSERTS_ENABLED
#ifdef NDEBUG
#define CORE_ASSERTS_ENABLED 0
#else
#define CORE_ASSERTS_ENABLED 1
#endif
#endif

namespace core
{
	// Called on a failed assert. Return to continue (tests use this); the default handler logs and aborts.
	using AssertHandler =
		void (*)(const char* expression, const char* message, const char* file, int line);

	// Replaces the handler and returns the previous one. Pass nullptr to restore the default (log + abort).
	AssertHandler SetAssertHandler(AssertHandler handler);

	// Used by the macros; reports through the current handler.
	void ReportAssertFailure
	(
		const char* expression,
		const char* message,
		const char* file,
		int line
	);
} // namespace core

#if CORE_ASSERTS_ENABLED
#define CORE_ASSERT(condition) \
	((condition) ? (void)0 : ::core::ReportAssertFailure(#condition, nullptr, __FILE__, __LINE__))
#define CORE_ASSERT_MESSAGE(condition, message) \
	((condition) ? (void)0 : ::core::ReportAssertFailure(#condition, (message), __FILE__, __LINE__))
#else
#define CORE_ASSERT(condition) ((void)0)
#define CORE_ASSERT_MESSAGE(condition, message) ((void)0)
#endif
