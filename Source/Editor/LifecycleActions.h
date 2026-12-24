// Source/Editor/LifecycleActions.h
// What the editor host does when the app is paused, resumed or about to be killed, and in which order: the autosave is written
// before the Vulkan surface is released (the release waits for the GPU without a limit and must not hold the save back).
// Host-free: no SDL, no Vulkan. Used by HandleEvent (EditorHost.cpp); tests: Tests/LifecycleActionsTests.cpp.

#pragma once

#include <array>

#include "Core/BasicTypes.h"

namespace editor
{
	// The lifecycle events the host reacts to (EditorHost.cpp maps the SDL event types to these). Only these five SDL events are
	// in the table; the quit event is handled on its own in HandleEvent and a destroyed window is not an event of it, so neither
	// saves or releases through LifecycleActionsFor.
	enum class LifecycleEvent : u8
	{
		OTHER,
		WILL_ENTER_BACKGROUND,
		DID_ENTER_BACKGROUND,
		DID_ENTER_FOREGROUND,
		TERMINATING,
		LOW_MEMORY,
	};

	enum class LifecycleStep : u8
	{
		NONE,
		SAVE_UNSAVED_WORK, // the process may end and asks nothing: written also with autosave off
		SAVE_SETTINGS, // the settings, the recent files and the dock layout; a quit writes them too, a killed app never gets there
		RELEASE_SURFACE,
	};

	inline constexpr u32 LIFECYCLE_STEP_COUNT = 3;

	// The steps for one event, in the order they run; a NONE entry ends the list.
	struct LifecycleActions
	{
		std::array<LifecycleStep, LIFECYCLE_STEP_COUNT> m_Steps = {};
	};

	// The app may be killed while it is in the background or low on memory: the unsaved work is written for the events that
	// warn of it (WILL_ENTER_BACKGROUND is the one the app is given time for; the later ones are kept in case it was missed).
	// A native Vulkan window releases its surface when the app goes to the background and when it comes back (Android destroys the
	// surface in the background; a paused app may see only the later event), and the next frame makes it again.
	// The save comes first when both run.
	[[nodiscard]] inline LifecycleActions LifecycleActionsFor(LifecycleEvent event, bool isNativeVulkan)
	{
		const bool isSavedAtRisk = event == LifecycleEvent::WILL_ENTER_BACKGROUND ||
			event == LifecycleEvent::DID_ENTER_BACKGROUND ||
			event == LifecycleEvent::TERMINATING ||
			event == LifecycleEvent::LOW_MEMORY;
		const bool isSurfaceEvent =
			event == LifecycleEvent::WILL_ENTER_BACKGROUND || event == LifecycleEvent::DID_ENTER_FOREGROUND;
		const bool isSurfaceReleased = isSurfaceEvent && isNativeVulkan;
		LifecycleActions actions;
		u32 count = 0;

		if (isSavedAtRisk)
		{
			actions.m_Steps[count] = LifecycleStep::SAVE_UNSAVED_WORK;
			++count;
			actions.m_Steps[count] = LifecycleStep::SAVE_SETTINGS;
			++count;
		}

		if (isSurfaceReleased)
		{
			actions.m_Steps[count] = LifecycleStep::RELEASE_SURFACE;
			++count;
		}

		return actions;
	}
} // namespace editor
