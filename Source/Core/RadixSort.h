// Source/Core/RadixSort.h
// RadixSortLsb: a stable least-significant-digit radix sort over 8-bit digits, on caller-owned buffers (no allocation).
//
// How it works:
//   - All digit histograms are counted in one scan.
//   - A digit every item shares is skipped, so a key whose high bytes are all zero costs no pass for them.
//   - Ties keep their input order.
//   - So it gives the same result as a comparison sort whose ties are broken by input position.
//
// USAGE:
//   // keys in the high 32 bits, the payload (an index) in the low 32: sort by bytes 4..7 only.
//   u64* sorted = core::RadixSortLsb(items, scratch, count, 4, 4,
//       [](u64 item, u32 byte) { return static_cast<u8>(item >> (byte * 8)); });
//   // `sorted` is `items` or `scratch`, whichever holds the result.

#pragma once

#include <array>

#include "Core/BasicTypes.h"

namespace core
{
	inline constexpr u32 RADIX_DIGIT_COUNT = 256; // values of one 8-bit digit
	// widest key: room for five 32-bit fields (ViewerBatchItem)
	inline constexpr u32 RADIX_MAX_KEY_BYTES = 24;

	// Sorts `count` items of `items` by the key bytes [firstByte, firstByte + byteCount), byte 0 the least significant;
	// `digitOf(item, byte)` returns that byte (u8) of an item's key. `scratch` holds `count` items. Returns the buffer that holds
	// the sorted items: `items` when an even number of passes ran, else `scratch`. A byteCount above 24 leaves items unchanged.
	template <typename T, typename DigitOf>
	T* RadixSortLsb(T* items, T* scratch, u32 count, u32 firstByte, u32 byteCount, DigitOf digitOf)
	{
		if (count < 2 || byteCount == 0 || byteCount > RADIX_MAX_KEY_BYTES)
		{
			return items;
		}

		// Only the rows in use are cleared: a short key on a short list should not pay for zeroing 24 KiB.
		std::array<std::array<u32, RADIX_DIGIT_COUNT>, RADIX_MAX_KEY_BYTES> counts;

		for (u32 byte = 0; byte < byteCount; ++byte)
		{
			counts[byte].fill(0);
		}

		for (u32 i = 0; i < count; ++i)
		{
			for (u32 byte = 0; byte < byteCount; ++byte)
			{
				const u32 digit = digitOf(items[i], firstByte + byte);

				++counts[byte][digit];
			}
		}

		T* from = items;
		T* to = scratch;

		for (u32 byte = 0; byte < byteCount; ++byte)
		{
			std::array<u32, RADIX_DIGIT_COUNT>& digitCounts = counts[byte];

			const u32 firstDigit = digitOf(from[0], firstByte + byte);

			if (digitCounts[firstDigit] == count)
			{
				continue; // every key has the same digit here: the pass would not move anything
			}

			u32 offset = 0;

			for (u32& digitCount : digitCounts)
			{
				const u32 itemsWithDigit = digitCount;
				digitCount = offset;
				offset += itemsWithDigit;
			}

			for (u32 i = 0; i < count; ++i)
			{
				const u32 digit = digitOf(from[i], firstByte + byte);

				to[digitCounts[digit]++] = from[i];
			}

			T* const sorted = to;
			to = from;
			from = sorted;
		}

		return from;
	}
} // namespace core
