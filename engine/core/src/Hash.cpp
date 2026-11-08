// engine/core/src/Hash.cpp
// XXH3 hashing (xxHash 0.8.2, BSD-2-Clause) behind core/Hash.h. The library is used as a header in this one file: it does not
// allocate (the streaming API, the only part that could, is compiled out) and has no threads or globals.
#include <core/Hash.h>

#define XXH_INLINE_ALL
#define XXH_NO_STREAM
#include <xxhash.h>

namespace core
{
u64 HashBytes64(const void* data, u64 size, u64 seed)
{
    return XXH3_64bits_withSeed(data, static_cast<size_t>(size), seed);
}

Hash128 HashBytes128(const void* data, u64 size, u64 seed)
{
    const XXH128_hash_t hash = XXH3_128bits_withSeed(data, static_cast<size_t>(size), seed);
    return { .m_Low = hash.low64, .m_High = hash.high64 };
}
}  // namespace core
