// Source/Test/TestSkip.h
// For a doctest test that cannot run here (a tool or file is missing): doctest has no runtime skip, so a plain `return`
// would count as a pass. Defined in DoctestMain.cpp; link engine::doctest.

#pragma once

namespace engine::test
{
	// Exit code of a run in which a test was skipped and none failed: CTest SKIP_RETURN_CODE.
	inline constexpr int EXIT_SKIPPED = 77;

	// Records that the current test could not run. Print the reason, call this, then return from the test.
	void MarkTestSkipped();
} // namespace engine::test
