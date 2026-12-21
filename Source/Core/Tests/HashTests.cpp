// Source/Core/Tests/HashTests.cpp
// FNV-1a known vectors (32 and 64 bit), constexpr use and the raw-bytes overload.

#include <algorithm>
#include <chrono>
#include <set>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Assert.h"
#include "Core/Hash.h"

TEST_CASE("Fnv1a32KnownVectors")
{
	CHECK(core::Fnv1a32("") == 0x811c9dc5u);
	CHECK(core::Fnv1a32("a") == 0xe40c292cu);
	CHECK(core::Fnv1a32("foobar") == 0xbf9cf968u);
}

TEST_CASE("Fnv1a64KnownVectors")
{
	CHECK(core::Fnv1a64("") == 0xcbf29ce484222325ull);
	CHECK(core::Fnv1a64("a") == 0xaf63dc4c8601ec8cull);
	CHECK(core::Fnv1a64("foobar") == 0x85944171f73967e8ull);
	CHECK(core::Fnv1a64("name", 7) == core::Fnv1a64(std::string_view("name"), 7));
}

TEST_CASE("Fnv1aIsConstexprAndBytesMatch")
{
	constexpr u32 compileTimeHash = core::Fnv1a32("foobar");
	static_assert(compileTimeHash == 0xbf9cf968u);
	const char bytes[] = { 'f', 'o', 'o', 'b', 'a', 'r' };
	CHECK(core::Fnv1a32(bytes, sizeof(bytes)) == compileTimeHash);
	CHECK(core::Fnv1a64Bytes(bytes, sizeof(bytes)) == core::Fnv1a64("foobar"));
}

TEST_CASE("HashBytes64KnownVectorAndProperties")
{
	// XXH3_64bits of the empty input with seed 0 (xxHash's own test vector).
	CHECK(core::HashBytes64(nullptr, 0) == 0x2D06800538D394C2ull);
	CHECK(core::HashBytes64(nullptr, 0, 1) != core::HashBytes64(nullptr, 0, 0));
	// Every prefix length from 0 to 400 bytes (the XXH3 code paths change at 16, 128 and 240) hashes differently.
	std::vector<u8> bytes(400);

	for (size_t i = 0; i < bytes.size(); ++i)
	{
		bytes[i] = static_cast<u8>(i * 31 + 7);
	}

	std::set<u64> seen;

	for (size_t size = 0; size <= bytes.size(); ++size)
	{
		seen.insert(core::HashBytes64(bytes.data(), size));
	}

	CHECK(seen.size() == bytes.size() + 1);
	// The value does not depend on the alignment of the input.
	std::vector<u8> shifted(bytes.size() + 1);
	std::copy(bytes.begin(), bytes.end(), shifted.begin() + 1);
	CHECK(core::HashBytes64(shifted.data() + 1, bytes.size()) == core::HashBytes64(bytes.data(), bytes.size()));
}

TEST_CASE("HashBytes64ChainsOrderDependent")
{
	const char a[] = "first range";
	const char b[] = "second range";
	const u64 ab = core::HashBytes64(b, sizeof(b), core::HashBytes64(a, sizeof(a)));
	const u64 ba = core::HashBytes64(a, sizeof(a), core::HashBytes64(b, sizeof(b)));
	CHECK(ab != ba);
	CHECK(ab == core::HashBytes64(b, sizeof(b), core::HashBytes64(a, sizeof(a)))); // stable
}

TEST_CASE("HashBytes128KnownVector")
{
	const core::Hash128 empty = core::HashBytes128(nullptr, 0);
	CHECK(empty.m_High == 0x99aa06d3014798d8ull); // XXH3_128bits of the empty input
	CHECK(empty.m_Low == 0x6001c324468d497full);
	const char text[] = "abc";
	CHECK(core::HashBytes128(text, 3).m_Low != core::HashBytes128(text, 3, 5).m_Low);
}

// Not an assertion on speed (machines differ): prints bytes per second of FNV-1a and XXH3 over the same 16 MiB, so a reader of the
// test log sees why byte ranges use XXH3 and names keep FNV.
TEST_CASE("HashThroughputFnvVersusXxh3")
{
	std::vector<u8> bytes(16u << 20);

	for (size_t i = 0; i < bytes.size(); ++i)
	{
		bytes[i] = static_cast<u8>(i * 2654435761u >> 24);
	}

	const auto timeMs = [&](auto&& hash)
	{
		const auto begin = std::chrono::steady_clock::now();
		volatile u64 sink = hash();
		MARK_UNUSED(sink);

		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
	};

	const double fnvMs = timeMs
	(
		[&]
		{
			return core::Fnv1a64Bytes(bytes.data(), bytes.size());
		}
	);

	const double xxhMs = timeMs
	(
		[&]
		{
			return core::HashBytes64(bytes.data(), bytes.size());
		}
	);

	MESSAGE("16 MiB: FNV-1a 64 ", fnvMs, " ms, XXH3 64 ", xxhMs, " ms");

	// A timing cannot fail, so the same run checks what a hash must do: repeat itself and notice one changed byte.
	const u64 fnvBefore = core::Fnv1a64Bytes(bytes.data(), bytes.size());
	const u64 xxhBefore = core::HashBytes64(bytes.data(), bytes.size());
	CHECK(fnvBefore == core::Fnv1a64Bytes(bytes.data(), bytes.size()));
	CHECK(xxhBefore == core::HashBytes64(bytes.data(), bytes.size()));
	bytes.back() ^= 1u;
	CHECK(fnvBefore != core::Fnv1a64Bytes(bytes.data(), bytes.size()));
	CHECK(xxhBefore != core::HashBytes64(bytes.data(), bytes.size()));
}
