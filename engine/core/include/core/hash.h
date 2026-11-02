// engine/core/include/core/hash.h
// FNV-1a 32 and 64 bit hashes: constexpr for string literals, runtime for raw bytes.
#pragma once

#include <cstddef>
#include <string_view>

#include <core/types.h>

namespace core
{
constexpr u32 FNV1A_32_OFFSET = 0x811c9dc5u;
constexpr u32 FNV1A_32_PRIME = 0x01000193u;
constexpr u64 FNV1A_64_OFFSET = 0xcbf29ce484222325ull;
constexpr u64 FNV1A_64_PRIME = 0x00000100000001b3ull;

constexpr u32 Fnv1a32(std::string_view text, u32 seed = FNV1A_32_OFFSET)
{
    u32 hash = seed;
    for (char c : text)
    {
        hash = (hash ^ static_cast<u8>(c)) * FNV1A_32_PRIME;
    }
    return hash;
}

constexpr u64 Fnv1a64(std::string_view text, u64 seed = FNV1A_64_OFFSET)
{
    u64 hash = seed;
    for (char c : text)
    {
        hash = (hash ^ static_cast<u8>(c)) * FNV1A_64_PRIME;
    }
    return hash;
}

inline u32 Fnv1a32(const void* data, u64 size, u32 seed = FNV1A_32_OFFSET)
{
    return Fnv1a32(std::string_view(static_cast<const char*>(data), static_cast<std::size_t>(size)), seed);
}

inline u64 Fnv1a64(const void* data, u64 size, u64 seed = FNV1A_64_OFFSET)
{
    return Fnv1a64(std::string_view(static_cast<const char*>(data), static_cast<std::size_t>(size)), seed);
}
}  // namespace core
