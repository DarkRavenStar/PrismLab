// Source/Render/DescriptorSetCache.h
// The table of the native Vulkan backend's descriptor-set cache: which row holds the set written for a tuple of resources,
// and which row to give up when the table is full.
//
// Split:
//   - The backend keeps the VkDescriptorSet of a row in an array of its own under the same row number.
//   - So nothing here needs Vulkan and the table is tested without a GPU.
//
// Memory:
//   - The capacity is fixed and all storage is taken by CreateDescriptorSetCache.
//   - That is the rows, the numbers of the free rows, and an open-addressing table of row numbers.
//   - The table uses linear probing and is at least twice as long as the rows, so every probe ends at an empty bucket.
//   - Removing a row moves the later rows of its probe run back, so no tombstones pile up.
//   - The rows in use are also linked from the newest use to the oldest.
//
// The rule the backend relies on:
//   - A row is given up only when the frame that last used it has COMPLETED on the GPU.
//   - EvictOldestCachedSet takes the newest completed frame and refuses a row used after it.
//
// Why:
//   - A row used by the frame being recorded, or by a frame still in flight, has its descriptor set bound.
//   - It is bound in command buffers the GPU has not finished, so it must stay as it was written.
//
// The completed frame:
//   - With one frame in flight it is the one before the open frame.
//   - With more, it is the newest frame that finished contiguously (the backend's VulkanDevice::m_CompletedFrameIndex).
//
// Destroyed resources:
//   - A destroyed resource is only listed (RetireCachedResource).
//   - The rows that name it leave together in one sweep, so destroying many resources does not walk the table once for each.
//   - Such a row must never be found again, so the owner sweeps before every lookup.
//   - FindCachedSet asserts that nothing is listed.
//
// Usage:
//     DescriptorSetCache cache;
//     CreateDescriptorSetCache(cache, CAPACITY);
//     if (RetireCachedResource(cache, destroyed)) { ...sweep now... }
//     SweepRetiredResources(cache); // ...and free the sets of cache.m_SweptRows
//     u32 row = FindCachedSet(cache, key, frame);
//     if (row == NO_CACHED_SET)
//     {
//         if (cache.m_FreeCachedSets.empty()) { ...EvictOldestCachedSet; none: use a set outside the cache... }
//         row = AddCachedSet(cache, key, frame);
//     }

#pragma once

#include <vector>

#include "Device.h"

#include "Core/BasicTypes.h"

namespace render
{
	inline constexpr u32 NO_CACHED_SET = 0xffffffffu;
	// Destroyed resources listed for one sweep; the owner sweeps at once when the list is full.
	inline constexpr u32 RETIRED_RESOURCE_CAPACITY = 1024;
	// The most resource words a key holds: every sampled texture and its sampler, the storage textures and the buffers.
	inline constexpr u32 DESCRIPTOR_SET_KEY_CAPACITY =
		2 * MAX_BOUND_TEXTURES + MAX_BOUND_STORAGE_TEXTURES + MAX_BOUND_STORAGE_BUFFERS;

	// What a descriptor set was written from.
	struct DescriptorSetKey
	{
		u32 m_SetLayout = 0;
		u32 m_ResourceCount = 0; // words of m_Resources in use
		// Packed handles in binding order: sampled textures, storage textures, buffers; then the samplers of the sampled textures.
		u64 m_Resources[DESCRIPTOR_SET_KEY_CAPACITY] = {};
	};

	struct CachedSetRow
	{
		DescriptorSetKey m_Key;
		u64 m_Hash = 0;
		u64 m_LastUsedFrame = 0;
		u32 m_NewerRow = NO_CACHED_SET; // the row used after this one
		u32 m_OlderRow = NO_CACHED_SET; // the row used before this one
		bool m_IsUsed = false;
	};

	struct DescriptorSetCache
	{
		std::vector<CachedSetRow> m_Rows; // the capacity
		std::vector<u32> m_Buckets; // row numbers, NO_CACHED_SET where empty; a power of two long
		std::vector<u32> m_FreeCachedSets; // rows that hold no set
		// destroyed resources (packed handles) whose rows are still in the table
		std::vector<u64> m_RetiredResources;
		std::vector<u32> m_SweptRows; // the rows the last sweep removed
		u32 m_NewestRow = NO_CACHED_SET;
		u32 m_OldestRow = NO_CACHED_SET;
	};

	// Empties the table and sizes it for `capacity` sets. Nothing below takes memory from the heap.
	void CreateDescriptorSetCache(DescriptorSetCache& cache, u32 capacity);

	u32 GetCachedSetCount(const DescriptorSetCache& cache);

	// The row of `key`, which `frame` now uses; NO_CACHED_SET when the key is not cached.
	u32 FindCachedSet(DescriptorSetCache& cache, const DescriptorSetKey& key, u64 frame);

	// A row for `key`, which must not be cached yet, used by `frame`; NO_CACHED_SET when every row is taken.
	u32 AddCachedSet(DescriptorSetCache& cache, const DescriptorSetKey& key, u64 frame);

	// Nothing changes when the row holds no set.
	void RemoveCachedSet(DescriptorSetCache& cache, u32 row);

	// Removes the row used longest ago and returns its number, when the GPU has finished the frame that used it
	// (m_LastUsedFrame <= `completedFrame`, the newest frame whose work, partial submissions included, has completed).
	// NO_CACHED_SET when that row is still in flight or being recorded (every younger row is too), or the table is empty.
	u32 EvictOldestCachedSet(DescriptorSetCache& cache, u64 completedFrame);

	// Lists a destroyed resource (the word a key holds for it). True when the list is full: sweep before listing another.
	bool RetireCachedResource(DescriptorSetCache& cache, u64 resource);

	// One pass over the table: removes every row that names a listed resource, whichever frame used it, leaves their numbers
	// in m_SweptRows (ascending) and empties the list.
	void SweepRetiredResources(DescriptorSetCache& cache);
} // namespace render
