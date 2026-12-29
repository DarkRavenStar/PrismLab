// Source/Core/Array.h
// Array<T>: a growable array that allocates from the Allocator it was given (Zig's ArrayList).
//
// Memory:
//   - It is for trivially copyable element types (DOD rows, handles, indices).
//   - Growth is one Reallocate, which an arena does in place when the array is its most recent allocation.
//   - It frees its memory in the destructor, so it is correct in both allocator modes.
//
// USAGE:
//   core::Array<u32> order(scratch);              // the allocator is a required argument
//   if (!core::Reserve(order, nodeCount)) { return Error::OUT_OF_MEMORY; }
//   if (!core::Push(order, index) || !core::SetCount(order, 10)) { return Error::OUT_OF_MEMORY; }
//   for (u32 value : order) { ... }
//   std::span<const u32> view = core::AsSpan(order);
//
// Errors:
//   - Push / Reserve / SetCount return false when the allocator is out of memory and leave the array unchanged.
//   - After a successful Reserve, PushReserved adds elements up to that capacity with nothing to check.

#pragma once

#include <cstring>
#include <span>
#include <type_traits>

#include "Core/Allocator.h"
#include "Core/Assert.h"
#include "Core/BasicTypes.h"

namespace core
{
	// First capacity of an array that grows from empty.
	inline constexpr u64 ARRAY_MINIMUM_CAPACITY = 8;

	template <typename T>
	struct Array
	{
		static_assert(std::is_trivially_copyable_v<T>, "core::Array moves elements with memcpy");

		Array() = delete; // the allocator must be passed

		explicit Array(Allocator allocator)
			: m_Allocator(allocator) {}

		~Array()
		{
			FreeArray(m_Allocator, m_Items, m_Capacity);
		}

		Array(const Array&) = delete;

		Array& operator=(const Array&) = delete;

		Array(Array&& other) noexcept
			: m_Items(other.m_Items)
			, m_Count(other.m_Count)
			, m_Capacity(other.m_Capacity)
			, m_Allocator(other.m_Allocator)
		{
			other.m_Items = nullptr;
			other.m_Count = 0;
			other.m_Capacity = 0;
		}

		Array& operator=(Array&& other) noexcept
		{
			if (this != &other)
			{
				FreeArray(m_Allocator, m_Items, m_Capacity);
				m_Items = other.m_Items;
				m_Count = other.m_Count;
				m_Capacity = other.m_Capacity;
				m_Allocator = other.m_Allocator;
				other.m_Items = nullptr;
				other.m_Count = 0;
				other.m_Capacity = 0;
			}

			return *this;
		}

		T& operator[](u64 index)
		{
			CORE_ASSERT(index < m_Count);

			return m_Items[index];
		}

		const T& operator[](u64 index) const
		{
			CORE_ASSERT(index < m_Count);

			return m_Items[index];
		}

		T* begin()
		{
			return m_Items;
		}

		T* end()
		{
			return m_Items + m_Count;
		}

		const T* begin() const
		{
			return m_Items;
		}

		const T* end() const
		{
			return m_Items + m_Count;
		}

		T* m_Items = nullptr;
		u64 m_Count = 0;
		u64 m_Capacity = 0;
		Allocator m_Allocator{};
	};

	// Growth may invalidate pointers and spans into the array; failure leaves it unchanged.
	template <typename T>
	[[nodiscard]] bool Reserve(Array<T>& array, u64 capacity)
	{
		if (capacity <= array.m_Capacity)
		{
			return true;
		}

		if (capacity > ~0ull / sizeof(T))
		{
			return false;
		}

		void* items =
			Reallocate(array.m_Allocator, array.m_Items, sizeof(T) * array.m_Capacity, sizeof(T) * capacity, alignof(T));

		if (!items)
		{
			return false;
		}

		array.m_Items = static_cast<T*>(items);
		array.m_Capacity = capacity;

		return true;
	}

	// The value parameters do not take part in deduction (std::type_identity_t), so Push(array, 0) works for any T.
	template <typename T>
	[[nodiscard]] bool Push(Array<T>& array, const std::type_identity_t<T>& value)
	{
		if (array.m_Count == array.m_Capacity)
		{
			const u64 grown = array.m_Capacity ? array.m_Capacity * 2 : ARRAY_MINIMUM_CAPACITY;
			const T copy = value; // `value` may live in the block that Reserve moves

			if (!Reserve(array, grown))
			{
				return false;
			}

			array.m_Items[array.m_Count++] = copy;

			return true;
		}

		array.m_Items[array.m_Count++] = value;

		return true;
	}

	// Grows with value-initialised elements (`fill` when given) or shrinks (capacity is kept).
	template <typename T>
	[[nodiscard]] bool SetCount(Array<T>& array, u64 count, const std::type_identity_t<T>& fill = T{})
	{
		const T copy = fill; // `fill` may live in the block that Reserve moves

		if (!Reserve(array, count))
		{
			return false;
		}

		for (u64 i = array.m_Count; i < count; ++i)
		{
			array.m_Items[i] = copy;
		}

		array.m_Count = count;

		return true;
	}

	// A push into room that Reserve made earlier: it cannot allocate, so there is no failure to report (asserted; in a
	// build without asserts a wrong reservation still grows the array as Push does).
	template <typename T>
	void PushReserved(Array<T>& array, const std::type_identity_t<T>& value)
	{
		CORE_ASSERT(array.m_Count < array.m_Capacity);
		MARK_UNUSED(Push(array, value));
	}

	// Keeps the allocated capacity; existing elements are no longer part of the array.
	template <typename T>
	void Clear(Array<T>& array)
	{
		array.m_Count = 0;
	}

	// The view borrows the array storage and is invalidated if that storage moves or is freed.
	template <typename T>
	std::span<T> AsSpan(Array<T>& array)
	{
		return std::span<T>(array.m_Items, static_cast<size_t>(array.m_Count));
	}

	// The view borrows the array storage and is invalidated if that storage moves or is freed.
	template <typename T>
	std::span<const T> AsSpan(const Array<T>& array)
	{
		return std::span<const T>(array.m_Items, static_cast<size_t>(array.m_Count));
	}
} // namespace core
