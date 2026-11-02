// engine/reflect/include/reflect/vector_ops.h
// VectorOpsFor<std::vector<T>>(): the type-erased size/data/resize table a FieldInfo uses for std::vector members.
// Included by generated .meta.cpp files only (both variants).
#pragma once

#include <type_traits>
#include <vector>

#include <reflect/reflect.h>

namespace reflect
{
namespace detail
{
template <typename Vector>
struct VectorOpsImpl
{
    using Element = typename Vector::value_type;
    static_assert(!std::is_same_v<Element, bool>, "std::vector<bool> has no contiguous storage: use std::vector<u8>");

    static u64 Size(const void* vector)
    {
        return static_cast<const Vector*>(vector)->size();
    }
    static void* Data(void* vector)
    {
        return static_cast<Vector*>(vector)->data();
    }
    static void Resize(void* vector, u64 size)
    {
        static_cast<Vector*>(vector)->resize(static_cast<size_t>(size));
    }

    static constexpr VectorOps OPS = { &Size, &Data, &Resize, static_cast<u32>(sizeof(Element)) };
};
} // namespace detail

template <typename Vector>
constexpr const VectorOps* VectorOpsFor()
{
    return &detail::VectorOpsImpl<Vector>::OPS;
}
} // namespace reflect
