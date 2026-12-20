// Source/Reflect/Bench/BenchWorld.h
// The container the JSON benchmark writes and reads: 10k fixture objects.

#pragma once

#include "Fixture200.h"

namespace bench
{
	META_STRUCT()

	struct World
	{
		std::vector<fixture::F7> m_Items;
	};

	// Bulk data: the case the binary format is for (vertex streams, caches). Memory equals the stored form.
	META_STRUCT()

	struct BulkPoint
	{
		f32 x = 0.0f;
		f32 y = 0.0f;
		f32 z = 0.0f;
		u32 m_Tag = 0;
	};

	META_STRUCT()

	struct BulkWorld
	{
		std::vector<BulkPoint> m_Points;
	};
} // namespace bench
