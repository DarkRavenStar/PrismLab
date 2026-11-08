// engine/core/include/core/Hash.h
// Two hash families:
//   FNV-1a 32 and 64 bit: constexpr for string literals (names, type ids), runtime for short strings.
//   XXH3 (xxHash 0.8.2, engine/core/third_party/xxhash): HashBytes64 / HashBytes128 for byte ranges of any size (cache keys,
//   asset keys, checksums). Several times faster than FNV-1a on large inputs, far better distribution; not constexpr.
// Rule of thumb: a name known at compile time uses Fnv1a64; bytes read at run time use HashBytes64. The two never mix in one key.
// Chaining: HashBytes64(second, size, HashBytes64(first, size)) feeds the first hash as the seed of the next range; it is a
// different value from hashing the concatenation, but stable and order dependent.
#pragma once

#include <cstddef>
#include <string_view>

#include <core/BasicTypes.h>

namespace core
{
constexpr u32 FNV1A_32_OFFSET_BASIS = 0x811c9dc5u;
constexpr u32 FNV1A_32_PRIME = 0x01000193u;
constexpr u64 FNV1A_64_OFFSET_BASIS = 0xcbf29ce484222325ull;
constexpr u64 FNV1A_64_PRIME = 0x00000100000001b3ull;

constexpr u32 Fnv1a32(std::string_view text, u32 seed = FNV1A_32_OFFSET_BASIS)
{
    u32 hash = seed;
    for (char c : text)
    {
        hash = (hash ^ static_cast<u8>(c)) * FNV1A_32_PRIME;
    }
    return hash;
}

constexpr u64 Fnv1a64(std::string_view text, u64 seed = FNV1A_64_OFFSET_BASIS)
{
    u64 hash = seed;
    for (char c : text)
    {
        hash = (hash ^ static_cast<u8>(c)) * FNV1A_64_PRIME;
    }
    return hash;
}

inline u32 Fnv1a32(const void* data, u64 size, u32 seed = FNV1A_32_OFFSET_BASIS)
{
    return Fnv1a32(std::string_view(static_cast<const char*>(data), static_cast<std::size_t>(size)), seed);
}

inline u64 Fnv1a64(const void* data, u64 size, u64 seed = FNV1A_64_OFFSET_BASIS)
{
    return Fnv1a64(std::string_view(static_cast<const char*>(data), static_cast<std::size_t>(size)), seed);
}

// XXH3 64-bit hash of a byte range, seeded. Same value on every platform and compiler (it does not depend on endianness or SIMD level).
u64 HashBytes64(const void* data, u64 size, u64 seed = 0);

struct Hash128
{
    u64 m_Low = 0;
    u64 m_High = 0;
    friend bool operator==(const Hash128& a, const Hash128& b)
    {
        return a.m_Low == b.m_Low && a.m_High == b.m_High;
    }
};

// XXH3 128-bit hash of a byte range, seeded: for keys that must not collide even across billions of entries (content addressing).
Hash128 HashBytes128(const void* data, u64 size, u64 seed = 0);
}  // namespace core
