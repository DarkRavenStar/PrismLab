// Source/Core/FlatMap.h
// FlatMap<Key, Value>: an open-addressed hash table (linear probing, power-of-two capacity) in one contiguous slot array.
//
// What it is for:
//   - Tables that are filled and looked up but never shrink one entry at a time.
//   - No tree or bucket nodes.
//   - One allocation per growth, and none once Reserve covered the size.
//   - There is no erase. Clear drops every entry and keeps the memory.
//
// Memory:
//   - Pointers and references into the map are invalidated by growth, clearing, assignment, or destruction.
//   - Copy and move assignment adopt the source's allocator (core::StdAllocator propagates).
//   - With an arena, the old slot array of a growth stays in the arena until it is reset.
//
// Keys and values:
//   - They must be default constructible.
//   - Lookup takes any type the hash and `==` accept.
//   - So a string map answers a std::string_view without building a std::string.
//
// USAGE:
//   core::FlatMap<u64, const TypeInfo*> byId;                 // slots from core::HeapAllocator()
//   core::FlatMap<u64, const TypeInfo*> scratchIds(scratch);   // slots from the allocator passed (an arena, a pool)
//   byId.Reserve(64);
//   byId.FindOrInsert(id) = type;
//   if (const TypeInfo** found = byId.Find(id)) { use(**found); }
//   byId.ForEach([](u64 key, const TypeInfo*& value) { ... });   // slot order, not insertion order

#pragma once

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"
#include "Core/Hash.h"
#include "Core/StdAllocator.h"

namespace core
{
	// Mixes the bits of an integer key (the SplitMix64 finaliser) so sequential ids spread over the table.
	struct IntegerHash
	{
		template <typename T>
		u64 operator()(T value) const
		{
			static_assert(std::is_integral_v<T> || std::is_enum_v<T>);
			u64 x = static_cast<u64>(value) + 0x9e3779b97f4a7c15ull;
			x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
			x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;

			return x ^ (x >> 31);
		}
	};

	struct StringHash
	{
		u64 operator()(std::string_view text) const
		{
			return HashBytes64(text.data(), text.size());
		}
	};

	template <typename Key, typename Value, typename Hash = IntegerHash>
	class FlatMap
	{
	public:
		// The slot array comes from the allocator given; a map made without one uses core::HeapAllocator().
		FlatMap()
			: m_Slots(StdAllocator<Slot>(HeapAllocator())) {}

		explicit FlatMap(Allocator allocator)
			: m_Slots(StdAllocator<Slot>(allocator)) {}

		FlatMap(const FlatMap&) = default;

		FlatMap& operator=(const FlatMap&) = default;

		// A moved-from map is empty: its slot vector is empty, so the count must be zero too.
		FlatMap(FlatMap&& other) noexcept
			: m_Slots(std::move(other.m_Slots))
			, m_Count(other.m_Count)
		{
			other.m_Slots.clear();
			other.m_Count = 0;
		}

		FlatMap& operator=(FlatMap&& other) noexcept
		{
			if (this != &other)
			{
				m_Slots = std::move(other.m_Slots);
				m_Count = other.m_Count;
				other.m_Slots.clear();
				other.m_Count = 0;
			}

			return *this;
		}

		// Entries in use.
		u64 Size() const
		{
			return m_Count;
		}

		bool Empty() const
		{
			return m_Count == 0;
		}

		// Room for `count` entries without growing.
		void Reserve(u64 count)
		{
			if (count > MAXIMUM_ENTRIES)
			{
				// refused: a larger request would overflow the capacity maths (and no table can hold it)
				return;
			}

			u64 capacity = m_Slots.empty() ? MINIMUM_CAPACITY : m_Slots.size();

			while (count * LOAD_DENOMINATOR >= capacity * LOAD_NUMERATOR)
			{
				capacity *= 2;
			}

			if (capacity > m_Slots.size())
			{
				Rehash(capacity);
			}
		}

		void Clear()
		{
			for (Slot& slot : m_Slots)
			{
				if (slot.m_IsUsed)
				{
					slot = Slot{};
				}
			}

			m_Count = 0;
		}

		// Returns nullptr when the key is absent.
		template <typename Query>
		Value* Find(const Query& key)
		{
			const u64 index = FindIndex(key);

			return index == NOT_FOUND ? nullptr : &m_Slots[index].m_Value;
		}

		// Returns nullptr when the key is absent.
		template <typename Query>
		const Value* Find(const Query& key) const
		{
			const u64 index = FindIndex(key);

			return index == NOT_FOUND ? nullptr : &m_Slots[index].m_Value;
		}

		template <typename Query>
		bool Contains(const Query& key) const
		{
			return FindIndex(key) != NOT_FOUND;
		}

		// The value of `key`, default constructed first when the key is new.
		Value& FindOrInsert(const Key& key)
		{
			bool isNew = false;

			return FindOrInsert(key, isNew);
		}

		// Sets `isNew` when a default-constructed value was inserted.
		Value& FindOrInsert(const Key& key, bool& isNew)
		{
			if ((m_Count + 1) * LOAD_DENOMINATOR >= m_Slots.size() * LOAD_NUMERATOR)
			{
				// `key` may refer into this map's own storage, which Reserve frees.
				const Key keyCopy = key;
				Reserve(m_Count + 1);

				return FindOrInsertNoGrow(keyCopy, isNew);
			}

			return FindOrInsertNoGrow(key, isNew);
		}

		// Calls visit(key, value) for every entry.
		template <typename Visitor>
		void ForEach(Visitor&& visit)
		{
			for (Slot& slot : m_Slots)
			{
				if (slot.m_IsUsed)
				{
					visit(std::as_const(slot.m_Key), slot.m_Value);
				}
			}
		}

		template <typename Visitor>
		void ForEach(Visitor&& visit) const
		{
			for (const Slot& slot : m_Slots)
			{
				if (slot.m_IsUsed)
				{
					visit(slot.m_Key, slot.m_Value);
				}
			}
		}

	private:
		Value& FindOrInsertNoGrow(const Key& key, bool& isNew)
		{
			const u64 mask = m_Slots.size() - 1;
			u64 index = Hash{}(key)&mask;

			while (m_Slots[index].m_IsUsed)
			{
				if (m_Slots[index].m_Key == key)
				{
					isNew = false;

					return m_Slots[index].m_Value;
				}

				index = (index + 1) & mask;
			}

			Slot& slot = m_Slots[index];
			slot.m_IsUsed = true;
			slot.m_Key = key;
			++m_Count;
			isNew = true;

			return slot.m_Value;
		}

		struct Slot
		{
			Key m_Key{};
			Value m_Value{};
			bool m_IsUsed = false;
		};

		static constexpr u64 NOT_FOUND = ~0ull;
		static constexpr u64 MINIMUM_CAPACITY = 16;
		// Largest Reserve accepted: keeps count * 4 and capacity * 3 far from u64 overflow
		static constexpr u64 MAXIMUM_ENTRIES = u64{ 1 } << 40;
		// grows at a load of 3 / 4: probe runs stay short
		static constexpr u64 LOAD_NUMERATOR = 3;
		static constexpr u64 LOAD_DENOMINATOR = 4;

		template <typename Query>
		u64 FindIndex(const Query& key) const
		{
			if (m_Count == 0)
			{
				return NOT_FOUND;
			}

			const u64 mask = m_Slots.size() - 1;
			u64 index = Hash{}(key)&mask;

			while (m_Slots[index].m_IsUsed)
			{
				if (m_Slots[index].m_Key == key)
				{
					return index;
				}

				index = (index + 1) & mask;
			}

			return NOT_FOUND;
		}

		void Rehash(u64 capacity)
		{
			StdVector<Slot> old = std::move(m_Slots);
			m_Slots.assign(capacity, Slot{});
			const u64 mask = capacity - 1;

			for (Slot& slot : old)
			{
				if (!slot.m_IsUsed)
				{
					continue;
				}

				u64 index = Hash{}(slot.m_Key) & mask;

				while (m_Slots[index].m_IsUsed)
				{
					index = (index + 1) & mask;
				}

				m_Slots[index] = std::move(slot);
			}
		}

		StdVector<Slot> m_Slots;
		u64 m_Count = 0;
	};
} // namespace core
