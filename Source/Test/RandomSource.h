// Source/Test/RandomSource.h
// The random numbers of the random tests: the same seed gives the same numbers with every standard library, and an
// environment variable asks a test for more seeds than the few it runs by default.

#pragma once

#include <cstdlib>

#include "Core/BasicTypes.h"

namespace engine::test
{
	// neighbouring seeds must not start from neighbouring states
	inline constexpr u32 SEED_MULTIPLIER = 2654435761u;

	// xorshift32. The state is never 0.
	struct RandomSource
	{
		u32 m_State = 1;

		u32 Next()
		{
			m_State ^= m_State << 13;
			m_State ^= m_State >> 17;
			m_State ^= m_State << 5;

			return m_State;
		}

		// 0 to limit - 1; 0 when limit is 0. The modulo bias does not matter in a test.
		u32 Below(u32 limit)
		{
			return limit == 0 ? 0u : Next() % limit;
		}

		bool Chance(u32 percent)
		{
			return Below(100) < percent;
		}

		// 0 to 1
		f32 Unit()
		{
			return static_cast<f32>(Next() & 0xffffu) / 65535.0f;
		}
	};

	// The sequence of one seed. Seeds are counted from 1.
	inline RandomSource MakeRandomSource(u32 seed)
	{
		const u32 state = seed * SEED_MULTIPLIER;

		return { .m_State = state == 0 ? 1u : state };
	}

	inline u32 EnvironmentNumber(const char* name, u32 fallback)
	{
		const char* const text = std::getenv(name);

		if (text == nullptr || text[0] == '\0')
		{
			return fallback;
		}

		return static_cast<u32>(std::strtoul(text, nullptr, 10));
	}
} // namespace engine::test
