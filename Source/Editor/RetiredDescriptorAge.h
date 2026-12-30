// Source/Editor/RetiredDescriptorAge.h
// When a panel descriptor set that the Vulkan UI host gave up may be freed: by the number of UI submissions made since.
// Host-free: no Vulkan, no SDL. Used by FlushRetiredDescriptors (VulkanUIHost.cpp); tests: Tests/RetiredDescriptorAgeTests.cpp.

#pragma once

#include <vector>

#include "Core/BasicTypes.h"

namespace editor
{
	// More retired sets than this are freed after a full device wait: they hold slots of the ImGui descriptor pool, which
	// must not run out while a frame is waiting for its retired sets to age.
	inline constexpr u32 RETIRED_DESCRIPTOR_FULL_FLUSH_LIMIT = 24;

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

	// True when the retired sets are freed after a device wait, all of them: a full flush was asked for (shutdown), or more than
	// RETIRED_DESCRIPTOR_FULL_FLUSH_LIMIT sets are queued.
	[[nodiscard]] inline bool ShouldWaitForRetiredDescriptors(u64 retiredCount, bool isFullFlush)
	{
		const bool hasTooManyRetired = retiredCount > RETIRED_DESCRIPTOR_FULL_FLUSH_LIMIT;

		return isFullFlush || hasTooManyRetired;
	}

	// Frees the entries of `retired` that no queued UI frame can read: each one is passed to `freeRetired`, the others stay in
	// `retired` in their order. `isWaitingForDevice` (the caller has waited for the device to be idle) frees every entry.
	// An entry has a member m_SubmitCountWhenRetired.
	template <typename RetiredDescriptor, typename FreeFunction>
	void FreeRetiredDescriptors
	(
		std::vector<RetiredDescriptor>& retired,
		u64 submitCount,
		u32 framesInFlight,
		bool isWaitingForDevice,
		FreeFunction freeRetired
	)
	{
		const u32 retiredCount = static_cast<u32>(retired.size());
		u32 keptCount = 0;

		for (u32 index = 0; index < retiredCount; ++index)
		{
			const RetiredDescriptor entry = retired[index];
			const bool isOldEnough = IsRetiredDescriptorFree(entry.m_SubmitCountWhenRetired, submitCount, framesInFlight);
			const bool isStillInFlight = !isWaitingForDevice && !isOldEnough;

			if (isStillInFlight)
			{
				retired[keptCount] = entry;
				++keptCount;

				continue;
			}

			freeRetired(entry);
		}

		retired.resize(keptCount);
	}

	// One flush of the retired list: waits for the device when ShouldWaitForRetiredDescriptors says so (and a device exists),
	// then frees what FreeRetiredDescriptors frees. `waitForIdle` returns true when freeing is safe afterwards (the device went
	// idle, or is lost); when it returns false nothing is freed and every entry stays for the next flush. Returns true when the
	// flush waited and freed every entry (the caller then also finishes what else waited for the device).
	template <typename RetiredDescriptor, typename WaitFunction, typename FreeFunction>
	[[nodiscard]] bool FlushRetiredDescriptorSets
	(
		std::vector<RetiredDescriptor>& retired,
		u64 submitCount,
		u32 framesInFlight,
		bool isFullFlush,
		bool hasDevice,
		WaitFunction waitForIdle,
		FreeFunction freeRetired
	)
	{
		const bool isWaitingForDevice = ShouldWaitForRetiredDescriptors(retired.size(), isFullFlush);

		if (isWaitingForDevice && hasDevice)
		{
			const bool isSafeToFree = waitForIdle();

			if (!isSafeToFree)
			{
				return false;
			}
		}

		FreeRetiredDescriptors(retired, submitCount, framesInFlight, isWaitingForDevice, freeRetired);

		return isWaitingForDevice;
	}
} // namespace editor
