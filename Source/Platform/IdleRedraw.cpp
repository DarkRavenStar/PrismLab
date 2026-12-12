// Source/Platform/IdleRedraw.cpp
// The idle redraw gate: change detection, the wait decision and the frame count arithmetic (all pure).
#include "Platform/IdleRedraw.h"

namespace platform
{
	bool IsIdleRedrawAllowed(const IdleRedrawRun& run)
	{
		return !run.m_IsHeadless && !run.m_IsScripted && !run.m_CountsFrames && !run.m_IsBenchmark;
	}

	bool HasIdleRedrawChange(const IdleRedrawFrame& frame)
	{
		return frame.m_HasInputEvent || frame.m_IsAnimating || frame.m_IsCameraMoving ||
			frame.m_HasPendingWork;
	}

	void NoteIdleRedrawFrame(IdleRedrawState& state, const IdleRedrawFrame& frame)
	{
		if (HasIdleRedrawChange(frame))
		{
			state.m_UnchangedFrameCount = 0;

			return;
		}

		// saturates instead of wrapping back to "busy" after 2^32 idle frames
		if (state.m_UnchangedFrameCount != ~0u)
		{
			++state.m_UnchangedFrameCount;
		}
	}

	u32 GetIdleWaitMilliseconds(const IdleRedrawConfig& config, IdleRedrawState& state)
	{
		if (!config.m_IsEnabled || config.m_KeepAliveMilliseconds == 0 ||
			state.m_UnchangedFrameCount < config.m_IdleAfterFrames)
		{
			return 0;
		}

		++state.m_WaitCount;

		return config.m_KeepAliveMilliseconds;
	}

	u64 CountIdleFrames(const IdleRedrawConfig& config, u32 frameMilliseconds, u64 idleMilliseconds)
	{
		if (frameMilliseconds == 0)
		{
			return 0; // no frame time: the count is undefined, report none rather than infinity
		}

		const u64 busyMilliseconds = static_cast<u64>(config.m_IdleAfterFrames) * frameMilliseconds;
		const bool waits = config.m_IsEnabled && config.m_KeepAliveMilliseconds > 0;

		if (!waits || idleMilliseconds <= busyMilliseconds)
		{
			return idleMilliseconds / frameMilliseconds;
		}

		// after the busy frames, each frame is one keep-alive wait plus the frame itself
		const u64 idleFrameMilliseconds =
			static_cast<u64>(config.m_KeepAliveMilliseconds) + frameMilliseconds;

		return config.m_IdleAfterFrames +
			(idleMilliseconds - busyMilliseconds) / idleFrameMilliseconds;
	}
} // namespace platform
