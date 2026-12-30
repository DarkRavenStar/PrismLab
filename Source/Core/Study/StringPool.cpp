// Source/Core/Study/StringPool.cpp
// Open-addressing intern table over a growing character buffer.

#include "Core/Study/StringPool.h"

#include <cstdint>
#include <cstring>

#include "Core/Hash.h"

namespace
{

	constexpr u32 INITIAL_SLOT_COUNT = 64;
	constexpr u32 MIN_CHARACTER_CAPACITY = 16;
	// offsets and capacities are 32 bits
	constexpr u64 MAX_CHARACTER_BUFFER_SIZE = 0xffffffffull;
	constexpr u32 MAX_SLOT_COUNT = 0x80000000u; // the largest power of two a u32 holds

	// Each string is stored as [u32 length][characters][NUL]; its id is the offset of the characters. The length is what
	// tells "a\0b" from "a" (the NUL terminator alone cannot), and the terminator keeps GetString usable as a C string.
	constexpr u64 LENGTH_PREFIX_SIZE = sizeof(u32);
	constexpr u64 STRING_OVERHEAD_SIZE = LENGTH_PREFIX_SIZE + 1; // prefix and terminator
	// The longest text that can ever fit: the buffer starts with the one-byte empty string, then this string's overhead.
	constexpr u64 MAX_TEXT_SIZE = MAX_CHARACTER_BUFFER_SIZE - 1 - STRING_OVERHEAD_SIZE;

	// The stored text at `offset` (a StringPoolID value), with its real length.
	std::string_view StoredText(const core::StringPool& pool, u32 offset)
	{
		u32 length = 0;
		std::memcpy(&length, pool.m_Characters + offset - LENGTH_PREFIX_SIZE, sizeof(length));

		return std::string_view(pool.m_Characters + offset, length);
	}

	// Linear probe for `text`; returns the slot holding it, or the empty slot where it would go.
	u32 FindSlot(const core::StringPool& pool, std::string_view text)
	{
		const u32 mask = pool.m_SlotCount - 1;
		u32 slot = core::Fnv1a32(text) & mask;

		while (pool.m_Slots[slot] != 0)
		{
			if (StoredText(pool, pool.m_Slots[slot]) == text)
			{
				break;
			}

			slot = (slot + 1) & mask;
		}

		return slot;
	}

	// Doubles the slot table. False (pool unchanged) when the table is at its largest size or memory runs out.
	bool GrowSlots(core::StringPool& pool)
	{
		if (pool.m_SlotCount >= MAX_SLOT_COUNT)
		{
			return false;
		}

		const u32 newSlotCount = pool.m_SlotCount * 2;
		u32* newSlots = AllocateZeroedArray<u32>(pool.m_Allocator, newSlotCount);

		if (!newSlots)
		{
			return false;
		}

		u32* oldSlots = pool.m_Slots;
		const u32 oldSlotCount = pool.m_SlotCount;
		pool.m_Slots = newSlots;
		pool.m_SlotCount = newSlotCount;

		for (u32 i = 0; i < oldSlotCount; ++i)
		{
			if (oldSlots[i] != 0)
			{
				pool.m_Slots[FindSlot(pool, StoredText(pool, oldSlots[i]))] = oldSlots[i];
			}
		}

		FreeArray(pool.m_Allocator, oldSlots, oldSlotCount);

		return true;
	}
} // namespace

namespace core
{
	core::StringPool CreateStringPool(u32 initialCharacterCapacity, Allocator allocator)
	{
		core::StringPool pool;
		pool.m_Allocator = allocator;
		pool.m_CharacterCapacity =
			initialCharacterCapacity < MIN_CHARACTER_CAPACITY
				? MIN_CHARACTER_CAPACITY
				: initialCharacterCapacity;
		pool.m_Characters = AllocateZeroedArray<char>(allocator, pool.m_CharacterCapacity);
		pool.m_UsedCharacterCount = 1; // byte 0 is the empty string
		pool.m_SlotCount = INITIAL_SLOT_COUNT;
		pool.m_Slots = AllocateZeroedArray<u32>(allocator, pool.m_SlotCount);

		if (!pool.m_Characters || !pool.m_Slots)
		{
			// out of memory: an empty pool, which InternString and FindString answer with a null id
			DestroyStringPool(pool);
		}

		return pool;
	}

	void DestroyStringPool(core::StringPool& pool)
	{
		if (IsValid(pool.m_Allocator))
		{
			FreeArray(pool.m_Allocator, pool.m_Characters, pool.m_CharacterCapacity);
			FreeArray(pool.m_Allocator, pool.m_Slots, pool.m_SlotCount);
		}

		pool = core::StringPool{};
	}

	core::StringPoolID FindString(const core::StringPool& pool, std::string_view text)
	{
		const bool isTextEmpty = text.empty();
		const size_t textSize = text.size();

		if (isTextEmpty || textSize > MAX_TEXT_SIZE || !pool.m_Slots)
		{
			return core::StringPoolID{};
		}

		return core::StringPoolID{ .m_Value = pool.m_Slots[FindSlot(pool, text)] };
	}

	core::StringPoolID InternString(core::StringPool& pool, std::string_view text)
	{
		const bool isTextEmpty = text.empty();
		const size_t textSize = text.size();

		if (isTextEmpty || textSize > MAX_TEXT_SIZE || !pool.m_Slots)
		{
			// nothing to store, too long for 32-bit offsets, or the pool failed to allocate
			return core::StringPoolID{};
		}

		u32 slot = FindSlot(pool, text);

		if (pool.m_Slots[slot] != 0)
		{
			return core::StringPoolID{ .m_Value = pool.m_Slots[slot] };
		}

		// 64-bit arithmetic: in u32 the slot product wraps at 2^30 slots and the string product at about 429 million strings
		if ((u64{ pool.m_StringCount } + 1) * 10 > u64{ pool.m_SlotCount } * 7) // keep load factor under 0.7
		{
			if (!GrowSlots(pool))
			{
				return core::StringPoolID{};
			}

			slot = FindSlot(pool, text);
		}
		// 64-bit sum: the 32-bit one could wrap and pass the capacity test with a buffer that is far too small.
		const u64 neededCharacterCount = pool.m_UsedCharacterCount + STRING_OVERHEAD_SIZE + text.size();

		if (neededCharacterCount > MAX_CHARACTER_BUFFER_SIZE)
		{
			return core::StringPoolID{};
		}

		if (neededCharacterCount > pool.m_CharacterCapacity)
		{
			u64 capacity = pool.m_CharacterCapacity;

			while (capacity < neededCharacterCount)
			{
				capacity *= 2;
			}

			if (capacity > MAX_CHARACTER_BUFFER_SIZE)
			{
				capacity = MAX_CHARACTER_BUFFER_SIZE;
			}

			// `text` may be a view into this buffer, which growing can move: keep its place and point at it again.
			const uintptr_t bufferStart = reinterpret_cast<uintptr_t>(pool.m_Characters);
			const uintptr_t textStart = reinterpret_cast<uintptr_t>(text.data());
			const bool isTextInBuffer = textStart >= bufferStart && textStart - bufferStart < pool.m_CharacterCapacity;
			char* grown =
				static_cast<char*>(Reallocate(pool.m_Allocator, pool.m_Characters, pool.m_CharacterCapacity, capacity, 1));

			if (!grown)
			{
				return core::StringPoolID{}; // the old buffer is still valid and still owned by the pool
			}

			if (isTextInBuffer)
			{
				text = std::string_view(grown + (textStart - bufferStart), text.size());
			}

			pool.m_Characters = grown;
			pool.m_CharacterCapacity = static_cast<u32>(capacity);
		}

		const u32 length = static_cast<u32>(text.size());
		std::memcpy(pool.m_Characters + pool.m_UsedCharacterCount, &length, sizeof(length));
		const u32 offset = pool.m_UsedCharacterCount + static_cast<u32>(LENGTH_PREFIX_SIZE);
		std::memcpy(pool.m_Characters + offset, text.data(), text.size());
		pool.m_Characters[offset + text.size()] = '\0';
		pool.m_UsedCharacterCount = static_cast<u32>(neededCharacterCount);
		pool.m_Slots[slot] = offset;
		++pool.m_StringCount;

		return core::StringPoolID{ .m_Value = offset };
	}

	const char* GetString(const core::StringPool& pool, core::StringPoolID id)
	{
		return pool.m_Characters + id.m_Value;
	}

	std::string_view GetStringView(const core::StringPool& pool, core::StringPoolID id)
	{
		return id.m_Value == 0 ? std::string_view() : StoredText(pool, id.m_Value);
	}
} // namespace core
