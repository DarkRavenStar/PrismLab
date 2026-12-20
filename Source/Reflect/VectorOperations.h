// Source/Reflect/VectorOperations.h
// VectorOperationsFor<std::vector<T>>(): the type-erased size/data/resize table a FieldInfo uses for std::vector members.
// Included by generated .meta.cpp files only when they contain vector fields.

#pragma once

#include <type_traits>
#include <vector>

#include "Reflect/Registry.h"

namespace reflect
{
	namespace detail
	{
		template <typename Vector>
		struct VectorOperationsImplementation
		{
			using ContainerTraits = typename Vector::value_type;
			static_assert(
				!std::is_same_v<ContainerTraits, bool>,
				"std::vector<bool> has no contiguous storage: use std::vector<u8>"
			);

			static u64 ElementCount(const void* vector)
			{
				return static_cast<const Vector*>(vector)->size();
			}

			static void* Data(void* vector)
			{
				return static_cast<Vector*>(vector)->data();
			}

			static void Resize(void* vector, u64 count)
			{
				static_cast<Vector*>(vector)->resize(static_cast<size_t>(count));
			}

			static constexpr VectorOperations OPERATIONS =
			{ &ElementCount,
															 &Data,
															 &Resize,
															 static_cast<u32>(sizeof(ContainerTraits
				)) };
		};
	} // namespace detail

	// The returned table has static storage; Vector must have contiguous elements and cannot be vector<bool>.
	template <typename Vector>
	constexpr const VectorOperations* VectorOperationsFor()
	{
		return &detail::VectorOperationsImplementation<Vector>::OPERATIONS;
	}
} // namespace reflect
