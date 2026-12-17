// Source/Core/StdAllocator.h
// StdAllocator<T>: the standard library allocator model over a core::Allocator, so std containers (hash maps, strings,
// containers of non-trivial types) take memory from an arena or a pool without std::pmr's virtual calls.
// USAGE:
//   core::StdUnorderedMap<u64, u32> seen(core::StdAllocator<u64>(scratch));
//   core::StdVector<Diagnostic> diagnostics{ core::StdAllocator<Diagnostic>(scratch) };
//   core::StdString key{ core::StdAllocator<char>(scratch) };
// Out of memory: logs and aborts (core code has no exceptions, and std containers have no other failure channel).

#pragma once

#include <cstddef>
#include <functional>
#include <limits>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "Core/Allocator.h"

namespace core
{
	// Logs and aborts; out of line so this header needs no <cstdlib> or Log.h.
	[[noreturn]] void ReportStdAllocatorOutOfMemory(u64 size);

	template <typename T>
	struct StdAllocator
	{
		using value_type = T;
		using propagate_on_container_copy_assignment = std::true_type;
		using propagate_on_container_move_assignment = std::true_type;
		using propagate_on_container_swap = std::true_type;
		using is_always_equal = std::false_type;

		StdAllocator() = delete; // the allocator is always passed: no hidden heap

		// The underlying allocator and its context must outlive the containers using this adapter.
		explicit StdAllocator(Allocator allocator)
			: m_Allocator(allocator) {}
		template <typename Other>
		StdAllocator(const StdAllocator<Other>& other) // NOLINT(google-explicit-constructor): rebinding is implicit
			: m_Allocator(other.m_Allocator)
		{}

		// Aborts if the underlying allocator cannot satisfy the request.
		T* allocate(size_t count)
		{
			if (count > std::numeric_limits<size_t>::max() / sizeof(T))
			{
				ReportStdAllocatorOutOfMemory(std::numeric_limits<u64>::max());
			}

			void* memory = Allocate(m_Allocator, sizeof(T) * count, alignof(T));

			if (!memory)
			{
				ReportStdAllocatorOutOfMemory(sizeof(T) * count);
			}

			return static_cast<T*>(memory);
		}

		void deallocate(T* items, size_t count)
		{
			Free(m_Allocator, items, sizeof(T) * count, alignof(T));
		}

		Allocator m_Allocator{};
	};

	template <typename T, typename Other>
	bool operator==(const StdAllocator<T>& a, const StdAllocator<Other>& b)
	{
		return a.m_Allocator.m_Context == b.m_Allocator.m_Context &&
			a.m_Allocator.m_Functions == b.m_Allocator.m_Functions;
	}

	template <typename T, typename Other>
	bool operator!=(const StdAllocator<T>& a, const StdAllocator<Other>& b)
	{
		return !(a == b);
	}

	template <typename T>
	using StdVector = std::vector<T, StdAllocator<T>>;

	using StdString = std::basic_string<char, std::char_traits<char>, StdAllocator<char>>;

	template <typename Key, typename Value, typename Hasher = std::hash<Key>, typename Equal = std::equal_to<Key>>
	using StdUnorderedMap = std::unordered_map<Key, Value, Hasher, Equal, StdAllocator<std::pair<const Key, Value>>>;
} // namespace core
