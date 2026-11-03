// engine/core/include/core/ListSpan.h
// ListSpan<T>: read-only span that also accepts a braced list; use it as a by-value function parameter only.
#pragma once

#include <cstddef>
#include <initializer_list>
#include <span>

#include <core/Assert.h>
#include <core/BasicTypes.h>

namespace core
{
template <typename T>
struct ListSpan
{
    const T* m_Data = nullptr;
    u32 m_Count = 0;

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
        : m_Data(list.begin())
        , m_Count(static_cast<u32>(list.size()))
    {
    }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

    ListSpan(std::span<const T> span)
        : m_Data(span.data())
        , m_Count(static_cast<u32>(span.size()))
    {
    }

    template <std::size_t Count>
    ListSpan(const T (&array)[Count])
        : m_Data(array)
        , m_Count(static_cast<u32>(Count))
    {
    }

    const T* begin() const
    {
        return m_Data;
    }
    const T* end() const
    {
        return m_Data + m_Count;
    }
    bool IsEmpty() const
    {
        return m_Count == 0;
    }

    const T& operator[](u32 index) const
    {
        CORE_ASSERT(index < m_Count);
        return m_Data[index];
    }
};
}  // namespace core
