// Source/Test/DoctestMain.cpp
// The one translation unit that holds doctest's implementation and main(); test executables link it through engine::doctest.
// The exit code is 0 (passed), 1 (failed) or EXIT_SKIPPED (passed, but a test called MarkTestSkipped).

#define DOCTEST_CONFIG_IMPLEMENT
#include <atomic>

#include "doctest/doctest.h"

#include "Test/TestSkip.h"

namespace
{
	std::atomic<bool> g_HasSkippedTest{ false };
} // namespace

namespace engine::test
{
	void MarkTestSkipped()
	{
		g_HasSkippedTest.store(true, std::memory_order_relaxed);
	}
} // namespace engine::test

int main(int argc, char** argv)
{
	doctest::Context context(argc, argv);
	const int result = context.run();

	const bool hasSkippedTest = g_HasSkippedTest.load(std::memory_order_relaxed);

	if (result == 0 && hasSkippedTest)
	{
		return engine::test::EXIT_SKIPPED;
	}

	return result;
}
