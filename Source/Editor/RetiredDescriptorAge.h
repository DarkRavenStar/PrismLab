// Source/Editor/RetiredDescriptorAge.h
// When a panel descriptor set that the Vulkan UI host gave up may be freed: by the number of UI submissions made since.
// Host-free: no Vulkan, no SDL. Used by FlushRetiredDescriptors (VulkanUIHost.cpp); tests: Tests/RetiredDescriptorAgeTests.cpp.

#pragma once

#include "Core/BasicTypes.h"

namespace editor
{
	// True when no queued UI frame can read a set that was retired after `submitCountWhenRetired` submissions, `submitCount`
	// being the submissions made now.
	//
	// Lifetime argument: the frames submitted before the retire may read the set, and so may the frame being built when it was
	// retired (its draw data can still hold the old texture id), which is submission number (retire count + 1) at the latest.
	// A frame slot is reused after at most `framesInFlight` submissions and only after its fence, which covers the earlier
	// submissions of the queue, so once more than `framesInFlight` submissions have been made since the retire, submission
	// (retire count + 1) has finished. At exactly `framesInFlight` more it may still run.
	[[nodiscard]] inline bool IsRetiredDescriptorFree(u64 submitCountWhenRetired, u64 submitCount, u32 framesInFlight)
	{
		return submitCount > submitCountWhenRetired + framesInFlight;
	}
} // namespace editor
