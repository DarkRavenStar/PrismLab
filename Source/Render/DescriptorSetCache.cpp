// Source/Render/DescriptorSetCache.cpp
// See DescriptorSetCache.h.

#include "DescriptorSetCache.h"

#include <algorithm>
#include <bit>
#include <cstring>

#include "Core/Assert.h"
#include "Core/Hash.h"

namespace
{

	constexpr u32 BUCKETS_PER_ROW = 2; // at least: the bucket count is the next power of two

	u64 HashKey(const render::DescriptorSetKey& key)
	{
		// The layout seeds the hash of the resource words; the count is the number of bytes hashed.
		return core::HashBytes64(key.m_Resources, key.m_ResourceCount * sizeof(u64), key.m_SetLayout);
	}

	bool IsSameKey(const render::DescriptorSetKey& a, const render::DescriptorSetKey& b)
	{
		if (a.m_SetLayout != b.m_SetLayout || a.m_ResourceCount != b.m_ResourceCount)
		{
			return false;
		}

		const bool areResourcesEqual = std::memcmp(a.m_Resources, b.m_Resources, a.m_ResourceCount * sizeof(u64)) == 0;

		return areResourcesEqual;
	}

	u32 BucketMask(const render::DescriptorSetCache& cache)
	{
		CORE_ASSERT(!cache.m_Buckets.empty()); // CreateDescriptorSetCache first

		return static_cast<u32>(cache.m_Buckets.size()) - 1;
	}

	// Where the probe run of a hash starts.
	u32 HomeBucket(const render::DescriptorSetCache& cache, u64 hash)
	{
		return static_cast<u32>(hash) & BucketMask(cache);
	}

	// Puts the row at the newest end of the use order.
	void LinkAsNewest(render::DescriptorSetCache& cache, u32 row)
	{
		render::CachedSetRow& entry = cache.m_Rows[row];
		entry.m_NewerRow = render::NO_CACHED_SET;
		entry.m_OlderRow = cache.m_NewestRow;

		if (cache.m_NewestRow != render::NO_CACHED_SET)
		{
			cache.m_Rows[cache.m_NewestRow].m_NewerRow = row;
		}

		cache.m_NewestRow = row;

		if (cache.m_OldestRow == render::NO_CACHED_SET)
		{
			cache.m_OldestRow = row;
		}
	}

	void Unlink(render::DescriptorSetCache& cache, u32 row)
	{
		const render::CachedSetRow& entry = cache.m_Rows[row];

		if (entry.m_NewerRow != render::NO_CACHED_SET)
		{
			cache.m_Rows[entry.m_NewerRow].m_OlderRow = entry.m_OlderRow;
		}
		else
		{
			cache.m_NewestRow = entry.m_OlderRow;
		}

		if (entry.m_OlderRow != render::NO_CACHED_SET)
		{
			cache.m_Rows[entry.m_OlderRow].m_NewerRow = entry.m_NewerRow;
		}
		else
		{
			cache.m_OldestRow = entry.m_NewerRow;
		}
	}

	// Empties the bucket of `row` and closes the gap: a later row of the probe run moves into the hole when the hole lies
	// between its home bucket and where it is, so a lookup that starts at its home still reaches it.
	void RemoveFromBuckets(render::DescriptorSetCache& cache, u32 row)
	{
		const u32 mask = BucketMask(cache);
		u32 hole = HomeBucket(cache, cache.m_Rows[row].m_Hash);

		while (cache.m_Buckets[hole] != row)
		{
			hole = (hole + 1) & mask;
		}

		for (u32 next = (hole + 1) & mask; cache.m_Buckets[next] != render::NO_CACHED_SET; next = (next + 1) & mask)
		{
			const u32 home = HomeBucket(cache, cache.m_Rows[cache.m_Buckets[next]].m_Hash);

			// Distances going forward around the table.
			if (((next - home) & mask) >= ((next - hole) & mask))
			{
				cache.m_Buckets[hole] = cache.m_Buckets[next];
				hole = next;
			}
		}

		cache.m_Buckets[hole] = render::NO_CACHED_SET;
	}
} // namespace

namespace render
{
	void CreateDescriptorSetCache(render::DescriptorSetCache& cache, u32 capacity)
	{
		// the bucket count is the next power of two of capacity * BUCKETS_PER_ROW, which must fit a u32
		CORE_ASSERT(capacity <= (1u << 30) / BUCKETS_PER_ROW);
		cache.m_Rows.assign(capacity, render::CachedSetRow{});
		cache.m_Buckets.assign(std::bit_ceil(capacity * BUCKETS_PER_ROW), render::NO_CACHED_SET);
		cache.m_FreeCachedSets.clear();
		cache.m_FreeCachedSets.reserve(capacity);

		// Taken from the back: the first set goes into row 0.
		for (u32 row = capacity; row > 0; --row)
		{
			cache.m_FreeCachedSets.push_back(row - 1);
		}

		cache.m_RetiredResources.clear();
		cache.m_RetiredResources.reserve(RETIRED_RESOURCE_CAPACITY);
		cache.m_SweptRows.clear();
		cache.m_SweptRows.reserve(capacity);
		cache.m_NewestRow = render::NO_CACHED_SET;
		cache.m_OldestRow = render::NO_CACHED_SET;
	}

	u32 GetCachedSetCount(const render::DescriptorSetCache& cache)
	{
		return static_cast<u32>(cache.m_Rows.size() - cache.m_FreeCachedSets.size());
	}

	u32 FindCachedSet(render::DescriptorSetCache& cache, const render::DescriptorSetKey& key, u64 frame)
	{
		// A row that names a destroyed resource may still be in the table until the sweep.
		CORE_ASSERT(cache.m_RetiredResources.empty());
		const u64 hash = HashKey(key);
		const u32 mask = BucketMask(cache);

		for (u32 bucket = HomeBucket(cache, hash); cache.m_Buckets[bucket] != render::NO_CACHED_SET;
			 bucket = (bucket + 1) & mask)
		{
			const u32 row = cache.m_Buckets[bucket];
			render::CachedSetRow& entry = cache.m_Rows[row];

			if (entry.m_Hash != hash)
			{
				continue;
			}

			const bool isSameKey = IsSameKey(entry.m_Key, key);

			if (!isSameKey)
			{
				continue;
			}

			entry.m_LastUsedFrame = frame;

			if (cache.m_NewestRow != row)
			{
				Unlink(cache, row);
				LinkAsNewest(cache, row);
			}

			return row;
		}

		return render::NO_CACHED_SET;
	}

	u32 AddCachedSet(render::DescriptorSetCache& cache, const render::DescriptorSetKey& key, u64 frame)
	{
		if (cache.m_FreeCachedSets.empty())
		{
			return render::NO_CACHED_SET;
		}

		const u32 row = cache.m_FreeCachedSets.back();
		cache.m_FreeCachedSets.pop_back();
		render::CachedSetRow& entry = cache.m_Rows[row];
		entry.m_Key = key;
		entry.m_Hash = HashKey(key);
		entry.m_LastUsedFrame = frame;
		entry.m_IsUsed = true;
		const u32 mask = BucketMask(cache);
		u32 bucket = HomeBucket(cache, entry.m_Hash);

		while (cache.m_Buckets[bucket] != render::NO_CACHED_SET)
		{
			bucket = (bucket + 1) & mask;
		}

		cache.m_Buckets[bucket] = row;
		LinkAsNewest(cache, row);

		return row;
	}

	void RemoveCachedSet(render::DescriptorSetCache& cache, u32 row)
	{
		if (!cache.m_Rows[row].m_IsUsed)
		{
			return;
		}

		RemoveFromBuckets(cache, row);
		Unlink(cache, row);
		cache.m_Rows[row] = render::CachedSetRow{};
		cache.m_FreeCachedSets.push_back(row);
	}

	u32 EvictOldestCachedSet(render::DescriptorSetCache& cache, u64 completedFrame)
	{
		// The use order follows the frames: when the oldest row is not complete yet, no younger row is either.
		const u32 row = cache.m_OldestRow;

		if (row == render::NO_CACHED_SET || cache.m_Rows[row].m_LastUsedFrame > completedFrame)
		{
			return render::NO_CACHED_SET;
		}

		RemoveCachedSet(cache, row);

		return row;
	}

	bool RetireCachedResource(render::DescriptorSetCache& cache, u64 resource)
	{
		cache.m_RetiredResources.push_back(resource);

		return cache.m_RetiredResources.size() >= RETIRED_RESOURCE_CAPACITY;
	}

	void SweepRetiredResources(render::DescriptorSetCache& cache)
	{
		cache.m_SweptRows.clear();

		if (cache.m_RetiredResources.empty())
		{
			return;
		}

		// Sorted once, so each word of each row is looked up in logarithmic time.
		std::sort(cache.m_RetiredResources.begin(), cache.m_RetiredResources.end());

		for (u32 row = 0; row < cache.m_Rows.size(); ++row)
		{
			const render::CachedSetRow& entry = cache.m_Rows[row];

			if (!entry.m_IsUsed)
			{
				continue;
			}

			bool isNamingRetired = false;

			for (u32 i = 0; i < entry.m_Key.m_ResourceCount && !isNamingRetired; ++i)
			{
				isNamingRetired = std::binary_search
				(
					cache.m_RetiredResources.begin(),
					cache.m_RetiredResources.end(),
					entry.m_Key.m_Resources[i]
				);
			}

			if (isNamingRetired)
			{
				RemoveCachedSet(cache, row);
				cache.m_SweptRows.push_back(row);
			}
		}

		cache.m_RetiredResources.clear();
	}
} // namespace render
