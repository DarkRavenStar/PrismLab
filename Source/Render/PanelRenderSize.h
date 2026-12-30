// Source/Render/PanelRenderSize.h
// The size of a render target that follows a UI panel: clamped to a sane range, aligned, and changed only when the panel
// has moved far enough (hysteresis) and then stayed there (settle frames), so a splitter drag does not recreate targets
// every frame. Host-free: no SDL, no ImGui, no device. The caller compares the tracked size with its target's and resizes.

#pragma once

#include <algorithm>

#include "Core/BasicTypes.h"

namespace render
{
	inline constexpr u32 PANEL_RENDER_MIN_SIZE = 64; // pixels per side
	// pixels per side: caps the memory and fill cost of a large panel; a 3840-wide (4K UHD) panel still renders 1:1
	inline constexpr u32 PANEL_RENDER_MAX_SIZE = 3840;
	// sides are rounded to the nearest multiple of this
	inline constexpr u32 PANEL_RENDER_ALIGNMENT = 8;
	// A change smaller than this on both sides is ignored.
	inline constexpr u32 PANEL_RENDER_HYSTERESIS_PIXELS = 32;
	// Updates in a row that must ask for the same (aligned) size before it is taken.
	inline constexpr u32 PANEL_RENDER_SETTLE_FRAMES = 4;

	struct PanelRenderSizeTracker
	{
		u32 m_CurrentWidth = 0; // the size to render at; 0 until the first update
		u32 m_CurrentHeight = 0;
		u32 m_PendingWidth = 0; // the size waiting to settle; 0 = none
		u32 m_PendingHeight = 0;
		u32 m_StableFrames = 0; // updates in a row that asked for the pending size
		u32 m_MinSize = PANEL_RENDER_MIN_SIZE;
		u32 m_MaxSize = PANEL_RENDER_MAX_SIZE;
		u32 m_HysteresisPixels = PANEL_RENDER_HYSTERESIS_PIXELS;
		u32 m_SettleFrames = PANEL_RENDER_SETTLE_FRAMES;
	};

	// One side of a requested size: rounded to the alignment and clamped to the tracker's range.
	inline u32 FitPanelRenderSide(const PanelRenderSizeTracker& tracker, u32 requested)
	{
		// the fields are public: a maximum below the minimum would make std::clamp undefined, so the minimum wins
		const u32 maxSize = std::max(tracker.m_MinSize, tracker.m_MaxSize);
		const u32 clamped = std::clamp(requested, tracker.m_MinSize, maxSize);
		const u32 aligned = (clamped + PANEL_RENDER_ALIGNMENT / 2) / PANEL_RENDER_ALIGNMENT * PANEL_RENDER_ALIGNMENT;

		return std::clamp(aligned, tracker.m_MinSize, maxSize);
	}

	inline void ClearPendingPanelRenderSize(PanelRenderSizeTracker& tracker)
	{
		tracker.m_PendingWidth = 0;
		tracker.m_PendingHeight = 0;
		tracker.m_StableFrames = 0;
	}

	// Call once per frame with the panel's size in pixels (0 = unknown: the first call then takes the default size, later
	// calls keep the current one). The first known size is taken at once. True when the current size changed.
	inline bool UpdatePanelRenderSize
	(
		PanelRenderSizeTracker& tracker,
		u32 requestedWidth,
		u32 requestedHeight,
		u32 defaultWidth,
		u32 defaultHeight
	)
	{
		const bool isUninitialized = tracker.m_CurrentWidth == 0;

		if (requestedWidth == 0 || requestedHeight == 0)
		{
			ClearPendingPanelRenderSize(tracker);

			if (!isUninitialized)
			{
				return false;
			}

			tracker.m_CurrentWidth = defaultWidth;
			tracker.m_CurrentHeight = defaultHeight;

			return true;
		}

		const u32 width = FitPanelRenderSide(tracker, requestedWidth);
		const u32 height = FitPanelRenderSide(tracker, requestedHeight);

		if (!isUninitialized)
		{
			const u32 widthChange = std::max(width, tracker.m_CurrentWidth) - std::min(width, tracker.m_CurrentWidth);

			const u32 heightChange = std::max(height, tracker.m_CurrentHeight) - std::min(height, tracker.m_CurrentHeight);

			const bool isUnchanged = widthChange == 0 && heightChange == 0;

			if (isUnchanged ||
				(widthChange < tracker.m_HysteresisPixels &&
					heightChange < tracker.m_HysteresisPixels))
			{
				ClearPendingPanelRenderSize(tracker);

				return false;
			}

			if (width == tracker.m_PendingWidth && height == tracker.m_PendingHeight)
			{
				++tracker.m_StableFrames;
			}
			else
			{
				tracker.m_PendingWidth = width;
				tracker.m_PendingHeight = height;
				tracker.m_StableFrames = 1;
			}

			if (tracker.m_StableFrames < tracker.m_SettleFrames)
			{
				return false;
			}
		}

		tracker.m_CurrentWidth = width;
		tracker.m_CurrentHeight = height;
		ClearPendingPanelRenderSize(tracker);

		return true;
	}

	// The last size a target could not be made at (the allocation was refused); 0 x 0 is none. The caller neither retries
	// nor warns again until it is asked for another size, so one refused size costs one attempt, not one per frame.
	struct RefusedRenderSize
	{
		u32 m_Width = 0;
		u32 m_Height = 0;
		u32 m_Age = 0; // updates that asked for this size since it was refused (AgeRefusedRenderSize)
	};

	// Updates asking for a refused size after which it is tried again: the memory may be free by then.
	inline constexpr u32 REFUSED_RENDER_SIZE_RETRY_UPDATES = 600;

	// Forgets the refusal when another size is asked for, or after REFUSED_RENDER_SIZE_RETRY_UPDATES updates asking for the
	// same one. Call once per update, before ShouldTryRenderSize.
	inline void AgeRefusedRenderSize(RefusedRenderSize& refused, u32 width, u32 height)
	{
		const bool isSameSize = width == refused.m_Width && height == refused.m_Height;

		if (!isSameSize || ++refused.m_Age >= REFUSED_RENDER_SIZE_RETRY_UPDATES)
		{
			refused = {};
		}
	}

	// True when width x height is worth an attempt: it is not the size last refused.
	inline bool ShouldTryRenderSize(const RefusedRenderSize& refused, u32 width, u32 height)
	{
		return width != refused.m_Width || height != refused.m_Height;
	}
} // namespace render
