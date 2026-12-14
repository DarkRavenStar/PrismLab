// Tools/Common/SIMDScan.h
// Portable byte scanning of the tools (prismlab_lint first): find the first byte of a small set, collect the offsets of every such byte, count one
// byte value, find a byte sequence (first-and-last-byte lanes, then a compare). One readable lane abstraction (SSE2 or AVX2 on x64, NEON on ARM64) under a scalar reference: every vector routine
// processes whole blocks with the lanes and hands the tail to the scalar routine, and Tools/Lint/Tests/LintTests.cpp proves that both give
// the same answers on random and edge-case buffers. Header-only, no allocation beyond the output vector.
// Define PRISMLINT_FORCE_SCALAR to build without vector code; PRISMLINT_AVX2 (with /arch:AVX2 or -mavx2) picks 32-byte lanes.

#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#if defined(PRISMLINT_FORCE_SCALAR)
#define PRISMLINT_LANES_NONE 1
#elif defined(__AVX2__)
#include <immintrin.h>
#define PRISMLINT_LANES_AVX2 1
#elif defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define PRISMLINT_LANES_SSE2 1
#elif defined(__ARM_NEON) || defined(_M_ARM64)
#include <arm_neon.h>
#define PRISMLINT_LANES_NEON 1
#else
#define PRISMLINT_LANES_NONE 1
#endif

namespace simdscan
{
	// Most distinct bytes one ByteSet looks for (each costs one compare per block).
	constexpr std::size_t BYTE_SET_MAX = 8;

	// The bytes a scan looks for, e.g. ByteSet("{}();") or ByteSet("\n").
	struct ByteSet
	{
		std::uint8_t m_Bytes[BYTE_SET_MAX] = {};
		std::size_t m_Count = 0;

		constexpr explicit ByteSet(std::string_view bytes)
		{
			for (const char c : bytes)
			{
				if (m_Count < BYTE_SET_MAX)
				{
					m_Bytes[m_Count++] = static_cast<std::uint8_t>(c);
				}
			}
		}

		constexpr bool Contains(std::uint8_t c) const
		{
			for (std::size_t i = 0; i < m_Count; ++i)
			{
				if (m_Bytes[i] == c)
				{
					return true;
				}
			}

			return false;
		}
	};

	// The reference implementation: plain loops, the definition of the right answer.
	namespace scalar
	{
		// Offset of the first byte at or after `from` that is in `set`, or `size` when there is none.
		inline std::size_t FindFirstOf(
			const char* data,
			std::size_t size,
			std::size_t from,
			const ByteSet& set
		)
		{
			for (std::size_t i = from; i < size; ++i)
			{
				if (set.Contains(static_cast<std::uint8_t>(data[i])))
				{
					return i;
				}
			}

			return size;
		}

		// Appends to `out` the offset (plus `base`) of every byte of [data, data + size) that is in `set`, in order.
		inline void CollectPositions(
			const char* data,
			std::size_t size,
			const ByteSet& set,
			std::vector<std::uint32_t>& out,
			std::size_t base = 0
		)
		{
			for (std::size_t i = 0; i < size; ++i)
			{
				if (set.Contains(static_cast<std::uint8_t>(data[i])))
				{
					out.push_back(static_cast<std::uint32_t>(base + i));
				}
			}
		}

		// Offset of the first occurrence of `needle` at or after `from`, or `size` when there is none.
		inline std::size_t FindSequence(
			const char* data,
			std::size_t size,
			std::size_t from,
			std::string_view needle
		)
		{
			const std::size_t found = std::string_view(data, size).find(needle, from);

			return found == std::string_view::npos ? size : found;
		}

		// Number of bytes equal to `value`.
		inline std::size_t CountByte(const char* data, std::size_t size, char value)
		{
			std::size_t count = 0;

			for (std::size_t i = 0; i < size; ++i)
			{
				count += data[i] == value ? 1 : 0;
			}

			return count;
		}
	} // namespace scalar

#if !defined(PRISMLINT_LANES_NONE)
	// One block of bytes and the four operations the scans need: load, broadcast, compare, or; and Mask, which turns a compare
	// result into an integer with BITS_PER_BYTE set bits per matching byte (1 on x64 movemask, 4 on NEON's narrowing shift).
	struct Lanes
	{
#if defined(PRISMLINT_LANES_AVX2)
		using Register = __m256i;
		static constexpr std::size_t WIDTH = 32;
		static constexpr unsigned BITS_PER_BYTE = 1;
		static constexpr const char* NAME = "avx2";

		static Register Load(const char* p)
		{
			return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
		}

		static Register Splat(std::uint8_t b)
		{
			return _mm256_set1_epi8(static_cast<char>(b));
		}

		static Register Equal(Register a, Register b)
		{
			return _mm256_cmpeq_epi8(a, b);
		}

		static Register Or(Register a, Register b)
		{
			return _mm256_or_si256(a, b);
		}

		static Register And(Register a, Register b)
		{
			return _mm256_and_si256(a, b);
		}

		static Register Zero()
		{
			return _mm256_setzero_si256();
		}

		static std::uint64_t Mask(Register r)
		{
			return static_cast<std::uint32_t>(_mm256_movemask_epi8(r));
		}
#elif defined(PRISMLINT_LANES_SSE2)
		using Register = __m128i;
		static constexpr std::size_t WIDTH = 16;
		static constexpr unsigned BITS_PER_BYTE = 1;
		static constexpr const char* NAME = "sse2";

		static Register Load(const char* p)
		{
			return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
		}

		static Register Splat(std::uint8_t b)
		{
			return _mm_set1_epi8(static_cast<char>(b));
		}

		static Register Equal(Register a, Register b)
		{
			return _mm_cmpeq_epi8(a, b);
		}

		static Register Or(Register a, Register b)
		{
			return _mm_or_si128(a, b);
		}

		static Register And(Register a, Register b)
		{
			return _mm_and_si128(a, b);
		}

		static Register Zero()
		{
			return _mm_setzero_si128();
		}

		static std::uint64_t Mask(Register r)
		{
			return static_cast<std::uint32_t>(_mm_movemask_epi8(r));
		}
#elif defined(PRISMLINT_LANES_NEON)
		using Register = uint8x16_t;
		static constexpr std::size_t WIDTH = 16;
		static constexpr unsigned BITS_PER_BYTE = 4;
		static constexpr const char* NAME = "neon";

		static Register Load(const char* p)
		{
			return vld1q_u8(reinterpret_cast<const std::uint8_t*>(p));
		}

		static Register Splat(std::uint8_t b)
		{
			return vdupq_n_u8(b);
		}

		static Register Equal(Register a, Register b)
		{
			return vceqq_u8(a, b);
		}

		static Register Or(Register a, Register b)
		{
			return vorrq_u8(a, b);
		}

		static Register And(Register a, Register b)
		{
			return vandq_u8(a, b);
		}

		static Register Zero()
		{
			return vdupq_n_u8(0);
		}

		static std::uint64_t Mask(Register r)
		{
			const uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(r), 4);

			return vget_lane_u64(vreinterpret_u64_u8(narrowed), 0);
		}
#endif
		// The bits of one byte in a Mask value.
		static constexpr std::uint64_t BYTE_BITS = (std::uint64_t{ 1 } << BITS_PER_BYTE) - 1;
	};

	// The broadcast registers of a ByteSet, built once per scan.
	struct SplatSet
	{
		Lanes::Register m_Splats[BYTE_SET_MAX];
		std::size_t m_Count = 0;

		explicit SplatSet(const ByteSet& set)
			: m_Count(set.m_Count)
		{
			for (std::size_t i = 0; i < set.m_Count; ++i)
			{
				m_Splats[i] = Lanes::Splat(set.m_Bytes[i]);
			}
		}

		// Mask of the bytes of the block at `p` that are in the set.
		std::uint64_t Match(const char* p) const
		{
			const Lanes::Register block = Lanes::Load(p);
			Lanes::Register hits = Lanes::Zero();

			for (std::size_t i = 0; i < m_Count; ++i)
			{
				hits = Lanes::Or(hits, Lanes::Equal(block, m_Splats[i]));
			}

			return Lanes::Mask(hits);
		}
	};

	// The vector implementation: whole blocks with Lanes, the tail with the scalar reference.
	namespace wide
	{
		inline std::size_t FindFirstOf(
			const char* data,
			std::size_t size,
			std::size_t from,
			const ByteSet& set
		)
		{
			const SplatSet splats(set);
			std::size_t i = from;

			for (; i + Lanes::WIDTH <= size; i += Lanes::WIDTH)
			{
				const std::uint64_t mask = splats.Match(data + i);

				if (mask != 0)
				{
					return i +
						static_cast<std::size_t>(std::countr_zero(mask)) / Lanes::BITS_PER_BYTE;
				}
			}

			return scalar::FindFirstOf(data, size, i, set);
		}

		inline void CollectPositions(
			const char* data,
			std::size_t size,
			const ByteSet& set,
			std::vector<std::uint32_t>& out,
			std::size_t base = 0
		)
		{
			const SplatSet splats(set);
			std::size_t i = 0;

			for (; i + Lanes::WIDTH <= size; i += Lanes::WIDTH)
			{
				for (std::uint64_t mask = splats.Match(data + i); mask != 0;)
				{
					const unsigned lane =
						static_cast<unsigned>(std::countr_zero(mask)) / Lanes::BITS_PER_BYTE;
					out.push_back(static_cast<std::uint32_t>(base + i + lane));
					mask &= ~(Lanes::BYTE_BITS << (lane * Lanes::BITS_PER_BYTE));
				}
			}

			scalar::CollectPositions(data + i, size - i, set, out, base + i);
		}

		// Both the first and the last byte of the needle must line up in a block before the bytes in between are compared, which
		// skips almost every block of ordinary text.
		inline std::size_t FindSequence(
			const char* data,
			std::size_t size,
			std::size_t from,
			std::string_view needle
		)
		{
			if (needle.size() < 2 || needle.size() > size)
			{
				return scalar::FindSequence(data, size, from, needle);
			}

			const Lanes::Register first = Lanes::Splat(static_cast<std::uint8_t>(needle.front()));
			const Lanes::Register last = Lanes::Splat(static_cast<std::uint8_t>(needle.back()));
			const std::size_t tail = needle.size() - 1;
			std::size_t i = from;

			for (; i + tail + Lanes::WIDTH <= size; i += Lanes::WIDTH)
			{
				const Lanes::Register hits = Lanes::And
				(
					Lanes::Equal(Lanes::Load(data + i), first),
					Lanes::Equal(Lanes::Load(data + i + tail), last)
				);

				for (std::uint64_t mask = Lanes::Mask(hits); mask != 0;)
				{
					const unsigned lane =
						static_cast<unsigned>(std::countr_zero(mask)) / Lanes::BITS_PER_BYTE;

					if (std::string_view(data + i + lane, needle.size()) == needle)
					{
						return i + lane;
					}

					mask &= ~(Lanes::BYTE_BITS << (lane * Lanes::BITS_PER_BYTE));
				}
			}

			return scalar::FindSequence(data, size, i, needle);
		}

		inline std::size_t CountByte(const char* data, std::size_t size, char value)
		{
			const char bytes[1] = { value };
			const SplatSet splats(ByteSet(std::string_view(bytes, 1)));
			std::size_t count = 0;
			std::size_t i = 0;

			for (; i + Lanes::WIDTH <= size; i += Lanes::WIDTH)
			{
				count += static_cast<std::size_t>(std::popcount(splats.Match(data + i))) /
					Lanes::BITS_PER_BYTE;
			}

			return count + scalar::CountByte(data + i, size - i, value);
		}
	} // namespace wide

	inline constexpr const char* BACKEND = Lanes::NAME;
	namespace active = wide;
#else
	inline constexpr const char* BACKEND = "scalar";
	namespace active = scalar;
#endif

	// The routines the linter calls: the vector ones when this build has lanes, else the scalar reference.
	inline std::size_t FindFirstOf(std::string_view text, std::size_t from, const ByteSet& set)
	{
		return active::FindFirstOf(text.data(), text.size(), from, set);
	}

	inline void CollectPositions(
		std::string_view text,
		const ByteSet& set,
		std::vector<std::uint32_t>& out
	)
	{
		active::CollectPositions(text.data(), text.size(), set, out);
	}

	inline std::size_t CountByte(std::string_view text, char value)
	{
		return active::CountByte(text.data(), text.size(), value);
	}

	// Offset of the first `needle` at or after `from`, or text.size() when there is none (an empty needle is found at `from`).
	inline std::size_t FindSequence(
		std::string_view text,
		std::size_t from,
		std::string_view needle
	)
	{
		return active::FindSequence(text.data(), text.size(), from, needle);
	}
} // namespace simdscan
