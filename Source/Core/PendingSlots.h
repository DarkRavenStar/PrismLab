// Source/Core/PendingSlots.h
// The slots of a resource table that still await some work, as plain rows: ascending and each slot once, so walking the list
// visits slots in the order a scan of the table would, and it never has more rows than the table. With the table's size
// reserved, adding takes nothing from the heap. Host-free, so it is tested without a GPU.

#pragma once

#include <algorithm>
#include <vector>

#include "Core/BasicTypes.h"

namespace core
{
	// Puts `slot` in its place; nothing changes when it is listed already.
	inline void AddPendingSlot(std::vector<u32>& slots, u32 slot)
	{
		const auto place = std::lower_bound(slots.begin(), slots.end(), slot);

		const auto listEnd = slots.end();
		const bool isListed = place != listEnd && *place == slot;

		if (!isListed)
		{
			slots.insert(place, slot);
		}
	}

	// Nothing changes when `slot` is not listed.
	inline void RemovePendingSlot(std::vector<u32>& slots, u32 slot)
	{
		const auto place = std::lower_bound(slots.begin(), slots.end(), slot);

		const auto listEnd = slots.end();
		const bool isListed = place != listEnd && *place == slot;

		if (isListed)
		{
			slots.erase(place);
		}
	}
} // namespace core
