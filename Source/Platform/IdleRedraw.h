// Source/Platform/IdleRedraw.h
// Event-driven redraw gate for an interactive loop.
//
// How it works:
//   - Once nothing has changed for a while and nothing animates, the loop waits for the next system event.
//   - The wait has a keep-alive timeout. The loop does not draw the same picture again.
//   - So an idle editor costs almost no GPU frames, battery or heat.
//   - Plain records and pure functions. The caller does the waiting.
//   - It calls SDL_WaitEventTimeout with a null event, which leaves the event in the queue for the loop's own poll.
//
// With the frame limiter (FrameLimiter.h):
//   - The limiter lowers the rate of the frames that are drawn.
//   - This gate skips frames that would show nothing new.

#pragma once

#include "Platform/PlatformConfig.h"

namespace platform
{
	struct IdleRedrawConfig
	{
		// false for benchmarks, tests and scripted runs: every frame is drawn
		bool m_IsEnabled = true;
		// frames without any change before the loop starts to wait (2 s at 60 frames per second); covers the animations an
		// event starts (a hover highlight, a scroll that coasts)
		u32 m_IdleAfterFrames = 120;
		// The longest wait for an event: an idle loop still draws this often, so work that ends without an event (a background
		// load, a shader compile, a tooltip delay) shows up at the latest after this time.
		u32 m_KeepAliveMilliseconds = 250;
	};

	// What kind of run the loop is in, for IsIdleRedrawAllowed.
	struct IdleRedrawRun
	{
		bool m_IsHeadless = false; // no window (smoke test, self test, screenshot, recorded tour)
		bool m_IsScripted = false; // a demo, a guided tour or the self test drives the frames
		// ends or measures after a number of frames (smoke, screenshot, timing report)
		bool m_CountsFrames = false;
		bool m_IsBenchmark = false; // the frame limit is off (--no-frame-limit)
	};

	// True only for an interactive run: idle waits would slow scripted and frame-counted runs (up to
	// m_KeepAliveMilliseconds per frame) and change what benchmarks measure.
	bool IsIdleRedrawAllowed(const IdleRedrawRun& run);

	// What one frame saw; filled by the caller after the frame.
	struct IdleRedrawFrame
	{
		bool m_HasInputEvent = false; // input, a window event or anything else from the system
		bool m_IsAnimating = false; // something moves by itself (a turntable, a running simulation)
		bool m_IsCameraMoving = false; // a view moves without input (inertia, a scripted camera)
		bool m_HasPendingWork = false; // a result is due soon (a load or compile the caller polls)
	};

	struct IdleRedrawState
	{
		u32 m_UnchangedFrameCount = 0; // consecutive frames without a change
		u64 m_WaitCount = 0; // how often GetIdleWaitMilliseconds asked for a wait (statistics)
	};

	// True when the frame showed or started a change: input, animation, camera motion or pending work.
	bool HasIdleRedrawChange(const IdleRedrawFrame& frame);

	// Call once after every drawn frame.
	void NoteIdleRedrawFrame(IdleRedrawState& state, const IdleRedrawFrame& frame);

	// Call before the next frame: 0 = draw it now; otherwise wait up to this many milliseconds for an event, then draw. Counts
	// the waits in state.m_WaitCount.
	u32 GetIdleWaitMilliseconds(const IdleRedrawConfig& config, IdleRedrawState& state);

	// Frames an idle loop draws in `idleMilliseconds` after its last change, when every frame takes `frameMilliseconds` (the
	// frame limiter's idle rest included) and no event arrives: the busy frames until m_IdleAfterFrames, then one frame per
	// keep-alive wait. Pure arithmetic for budgets and tests.
	u64 CountIdleFrames(const IdleRedrawConfig& config, u32 frameMilliseconds, u64 idleMilliseconds);
} // namespace platform
