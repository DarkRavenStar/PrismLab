// engine/core/include/core/list_span.h
// ListSpan<T>: read-only span that also accepts a braced list; use it as a by-value function parameter only.
#pragma once

#include <cstddef>
#include <initializer_list>
#include <span>

#include <core/assert.h>
#include <core/types.h>

namespace core
{
template <typename T>
struct ListSpan
{
    const T* data = nullptr;
    u32 count = 0;

    ListSpan() = default;

        // The braced list lives until the end of the full expression (the call), so a ListSpan built from one must
        // not be stored. Use std::span or your own array for anything that outlives the call.
#if defined(__GNUC__) && !defined(__clang__)
// GCC warns that the list does not outlive the member; that is the documented contract of this type (by-value
// parameters only), so the warning is silenced for this constructor.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winit-list-lifetime"
#endif
    ListSpan(std::initializer_list<T> list)
        : data(list.begin())
        , count(static_cast<u32>(list.size()))
    {
    }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

    ListSpan(std::span<const T> span)
        : data(span.data())
        , count(static_cast<u32>(span.size()))
    {
    }

    template <std::size_t N>
    ListSpan(const T (&array)[N])
        : data(array)
        , count(static_cast<u32>(N))
    {
    }

    const T* begin() const
    {
        return data;
    }
    const T* end() const
    {
        return data + count;
    }
    bool Empty() const
    {
        return count == 0;
    }

    const T& operator[](u32 index) const
    {
        CORE_ASSERT(index < count);
        return data[index];
    }
};
}  // namespace core
