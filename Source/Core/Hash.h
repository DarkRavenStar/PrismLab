// Source/Core/Hash.h
//
// Two hash families:
//   - FNV-1a 32 and 64 bit: constexpr for string literals (names, type ids), runtime for short strings.
//   - XXH3 (xxHash 0.8.2, ThirdParty/xxhash): HashBytes64 / HashBytes128 for byte ranges of any size.
//     Such ranges are cache keys, asset keys and checksums.
//     Several times faster than FNV-1a on large inputs, far better distribution. Not constexpr.
//
// Which one:
//   - A name known at compile time uses Fnv1a64. Bytes read at run time use HashBytes64.
//   - A key made of both chains them through the seed and never hashes the same bytes with both.
//     One such key is the texture cache key: FNV for the small numbers, XXH3 for the pixels.
//
// Chaining:
//   - HashBytes64(second, size, HashBytes64(first, size)) feeds the first hash as the seed of the next range.
//   - It is a different value from hashing the concatenation, but stable and order dependent.

#pragma once

#include <cstddef>
#include <string_view>

#include "Core/BasicTypes.h"

namespace core
{
	inline constexpr u32 FNV1A_32_OFFSET_BASIS = 0x811c9dc5u;
	inline constexpr u32 FNV1A_32_PRIME = 0x01000193u;
	inline constexpr u64 FNV1A_64_OFFSET_BASIS = 0xcbf29ce484222325ull;
	inline constexpr u64 FNV1A_64_PRIME = 0x00000100000001b3ull;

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

	// FNV-1a 64 over the 8 little-endian bytes of `value` (a number fed into a text hash, independent of the host's byte order).
	constexpr u64 Fnv1a64Number(u64 value, u64 seed)
	{
		u64 hash = seed;

		for (u32 byte = 0; byte < 8; ++byte)
		{
			hash = (hash ^ ((value >> (byte * 8)) & 0xffu)) * FNV1A_64_PRIME;
		}

		return hash;
	}

	// Layout hash of a struct: its size and alignment, then for each field in declaration order its name, its type as
	// spelled in the header (the element type for containers) and its byte offset. Two builds give the same number exactly
	// when those agree, so a saved file can tell whether the struct it was written with is the one reading it.
	// reflect::LayoutHashOf computes it from a reflected TypeInfo at run time.
	constexpr u64 LayoutHashBegin(u64 size, u64 alignment)
	{
		return Fnv1a64Number(alignment, Fnv1a64Number(size, FNV1A_64_OFFSET_BASIS));
	}

	constexpr u64 LayoutHashField(u64 hash, std::string_view name, std::string_view type, u64 offset)
	{
		return Fnv1a64Number(offset, Fnv1a64(type, Fnv1a64(name, hash)));
	}

	inline u32 Fnv1a32(const void* data, u64 size, u32 seed = FNV1A_32_OFFSET_BASIS)
	{
		return Fnv1a32(std::string_view(static_cast<const char*>(data), static_cast<std::size_t>(size)), seed);
	}

	inline u64 Fnv1a64Bytes(const void* data, u64 size, u64 seed = FNV1A_64_OFFSET_BASIS)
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
} // namespace core
