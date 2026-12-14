// Source/UI/SelectionBitset.h
// A selection flag per node or frame, packed 64 to a u64 word: 8x smaller than one byte per item, a clear is N/64 stores and
// walking the selected items costs O(selected + N/64) (std::countr_zero skips whole empty words) instead of O(N).
//
// Invariant: the bits at and above Size() in the last word are always zero, so Count and ==, and the word walk, never see
// them. Test of an index at or past Size() is false; Set, Clear and Toggle of one are ignored.

#pragma once

#include <algorithm>
#include <bit>
#include <concepts>
#include <cstddef>
#include <initializer_list>
#include <iterator>
#include <ranges>
#include <vector>

#include "Core/BasicTypes.h"

namespace ui
{
	inline constexpr u32 SELECTION_BITS_PER_WORD = 64;

	class SelectionBitset
	{
	public:
		SelectionBitset() = default;

		// Bit i is set when bits[i] is not 0 (tests write a selection as { 0, 1 }).
		SelectionBitset(std::initializer_list<int> bits)
		{
			Resize(static_cast<u32>(bits.size()));
			u32 index = 0;

			for (const int bit : bits)
			{
				Set(index++, bit != 0);
			}
		}

		// From one byte per item (not 0 = selected): for callers that still hold selection flags as bytes. It allocates, so the
		// canvas and the document edits do not use it per frame.
		template <std::ranges::contiguous_range Bytes>
			requires std::same_as<std::ranges::range_value_t<Bytes>, u8>
		SelectionBitset(const Bytes& bytes)
		{
			Resize(static_cast<u32>(std::ranges::size(bytes)));
			u32 index = 0;

			for (const u8 byte : bytes)
			{
				Set(index++, byte != 0);
			}
		}

		u32 Size() const
		{
			return m_Size;
		}

		bool IsEmpty() const
		{
			return m_Size == 0;
		}

		// Grows or shrinks to `count` bits; new bits are clear and kept bits are kept.
		void Resize(u32 count)
		{
			m_Words.resize(WordCountFor(count), 0);
			m_Size = count;
			MaskTail();
		}

		// `count` bits, all set to `value`.
		void Assign(u32 count, bool value)
		{
			m_Words.assign(WordCountFor(count), value ? ~u64(0) : u64(0));
			m_Size = count;
			MaskTail();
		}

		bool Test(u32 index) const
		{
			return index < m_Size &&
				((m_Words[index / SELECTION_BITS_PER_WORD] >> (index % SELECTION_BITS_PER_WORD)) &
				 1u) != 0;
		}

		bool operator[](u32 index) const
		{
			return Test(index);
		}

		void Set(u32 index)
		{
			if (index < m_Size)
			{
				m_Words[index / SELECTION_BITS_PER_WORD] |= u64(1)
					<< (index % SELECTION_BITS_PER_WORD);
			}
		}

		void Set(u32 index, bool value)
		{
			if (value)
			{
				Set(index);
			}
			else
			{
				Clear(index);
			}
		}

		void Clear(u32 index)
		{
			if (index < m_Size)
			{
				m_Words[index / SELECTION_BITS_PER_WORD] &=
					~(u64(1) << (index % SELECTION_BITS_PER_WORD));
			}
		}

		void Toggle(u32 index)
		{
			if (index < m_Size)
			{
				m_Words[index / SELECTION_BITS_PER_WORD] ^= u64(1)
					<< (index % SELECTION_BITS_PER_WORD);
			}
		}

		// Clears every bit; the size stays.
		void ClearAll()
		{
			std::fill(m_Words.begin(), m_Words.end(), u64(0));
		}

		// Sets every bit; the size stays.
		void SetAll()
		{
			std::fill(m_Words.begin(), m_Words.end(), ~u64(0));
			MaskTail();
		}

		u32 Count() const
		{
			u32 count = 0;

			for (const u64 word : m_Words)
			{
				count += static_cast<u32>(std::popcount(word));
			}

			return count;
		}

		bool Any() const
		{
			return std::ranges::any_of
			(
				m_Words,
				[](u64 word) { return word != 0; }
			);
		}

		// Calls visit(index) for every set bit in ascending order. The bits are read a word at a time, so `visit` may Clear
		// the bit it is given (or any lower one) but must not Resize.
		template <typename Visit>
		void ForEachSetBit(Visit&& visit) const
		{
			for (u32 wordIndex = 0; wordIndex < m_Words.size(); ++wordIndex)
			{
				u64 word = m_Words[wordIndex];

				while (word != 0)
				{
					const u32 bit = static_cast<u32>(std::countr_zero(word));
					word &= word - 1; // drop the lowest set bit
					visit(wordIndex * SELECTION_BITS_PER_WORD + bit);
				}
			}
		}

		// The set indices in ascending order, appended to `out` (cleared first; its capacity is reused).
		void CollectSetBits(std::vector<u32>& out) const
		{
			out.clear();
			ForEachSetBit([&out](u32 index) { out.push_back(index); });
		}

		bool operator==(const SelectionBitset& other) const = default;

	private:
		static std::size_t WordCountFor(u32 count)
		{
			return (static_cast<std::size_t>(count) + SELECTION_BITS_PER_WORD - 1) /
				SELECTION_BITS_PER_WORD;
		}

		// Zeroes the bits past m_Size in the last word.
		void MaskTail()
		{
			const u32 tailBits = m_Size % SELECTION_BITS_PER_WORD;

			if (tailBits != 0)
			{
				m_Words.back() &= (u64(1) << tailBits) - 1;
			}
		}

		std::vector<u64> m_Words;
		u32 m_Size = 0;
	};
} // namespace ui
