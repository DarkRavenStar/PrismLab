// Source/Editor/Tests/LifecycleActionsTests.cpp
// The steps the editor host takes on a lifecycle event (Editor/LifecycleActions.h), and their order, without a window.

#include <array>

#include "doctest/doctest.h"

#include "Editor/LifecycleActions.h"

namespace
{
	constexpr editor::LifecycleStep NONE = editor::LifecycleStep::NONE;
	constexpr editor::LifecycleStep UNSAVED = editor::LifecycleStep::SAVE_UNSAVED_WORK;
	constexpr editor::LifecycleStep SETTINGS = editor::LifecycleStep::SAVE_SETTINGS;
	constexpr editor::LifecycleStep RELEASE = editor::LifecycleStep::RELEASE_SURFACE;

	using Steps = std::array<editor::LifecycleStep, editor::LIFECYCLE_STEP_COUNT>;

	struct MatrixRow
	{
		editor::LifecycleEvent m_Event = editor::LifecycleEvent::OTHER;
		bool m_IsNativeVulkan = false;
		Steps m_Expected = {};
	};
} // namespace

TEST_CASE("the five lifecycle events and any other event run the expected steps for a native Vulkan window or another")
{
	const std::array<MatrixRow, 12> matrix =
	{
		{
			{
				.m_Event = editor::LifecycleEvent::WILL_ENTER_BACKGROUND,
				.m_IsNativeVulkan = true,
				.m_Expected = { UNSAVED, SETTINGS, RELEASE },
			},
			{
				.m_Event = editor::LifecycleEvent::WILL_ENTER_BACKGROUND,
				.m_IsNativeVulkan = false,
				.m_Expected = { UNSAVED, SETTINGS, NONE },
			},
			{
				.m_Event = editor::LifecycleEvent::DID_ENTER_BACKGROUND,
				.m_IsNativeVulkan = true,
				.m_Expected = { UNSAVED, SETTINGS, NONE },
			},
			{
				.m_Event = editor::LifecycleEvent::DID_ENTER_BACKGROUND,
				.m_IsNativeVulkan = false,
				.m_Expected = { UNSAVED, SETTINGS, NONE },
			},
			{
				.m_Event = editor::LifecycleEvent::DID_ENTER_FOREGROUND,
				.m_IsNativeVulkan = true,
				.m_Expected = { RELEASE, NONE, NONE },
			},
			{
				.m_Event = editor::LifecycleEvent::DID_ENTER_FOREGROUND,
				.m_IsNativeVulkan = false,
				.m_Expected = { NONE, NONE, NONE },
			},
			{
				.m_Event = editor::LifecycleEvent::TERMINATING,
				.m_IsNativeVulkan = true,
				.m_Expected = { UNSAVED, SETTINGS, NONE },
			},
			{
				.m_Event = editor::LifecycleEvent::TERMINATING,
				.m_IsNativeVulkan = false,
				.m_Expected = { UNSAVED, SETTINGS, NONE },
			},
			{
				.m_Event = editor::LifecycleEvent::LOW_MEMORY,
				.m_IsNativeVulkan = true,
				.m_Expected = { UNSAVED, SETTINGS, NONE },
			},
			{
				.m_Event = editor::LifecycleEvent::LOW_MEMORY,
				.m_IsNativeVulkan = false,
				.m_Expected = { UNSAVED, SETTINGS, NONE },
			},
			{
				.m_Event = editor::LifecycleEvent::OTHER,
				.m_IsNativeVulkan = true,
				.m_Expected = { NONE, NONE, NONE },
			},
			{
				.m_Event = editor::LifecycleEvent::OTHER,
				.m_IsNativeVulkan = false,
				.m_Expected = { NONE, NONE, NONE },
			},
		},
	};

	for (const MatrixRow& row : matrix)
	{
		const editor::LifecycleActions actions = editor::LifecycleActionsFor(row.m_Event, row.m_IsNativeVulkan);

		CHECK(actions.m_Steps == row.m_Expected);
	}
}

TEST_CASE("going to the background saves before the surface is released, so a stalled release cannot hold the save back")
{
	const editor::LifecycleActions actions = editor::LifecycleActionsFor(editor::LifecycleEvent::WILL_ENTER_BACKGROUND, true);

	REQUIRE(actions.m_Steps[0] == UNSAVED);
	REQUIRE(actions.m_Steps[1] == SETTINGS);
	REQUIRE(actions.m_Steps[2] == RELEASE);
}
