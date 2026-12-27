// Source/Core/HalfFloat.cpp
// IEEE half precision conversion (Source/Render/Tests/IBLTests.cpp checks the rounding and the edge values).

#include "Core/HalfFloat.h"

#include <cstring>

namespace core
{
	u16 FloatToHalf(f32 value)
	{
		u32 bits;
		std::memcpy(&bits, &value, sizeof bits);
		const u32 sign = (bits >> 16) & 0x8000u;
		const i32 exponent = static_cast<i32>((bits >> 23) & 0xffu) - 127 + 15;
		u32 mantissa = bits & 0x7fffffu;

		if (((bits >> 23) & 0xffu) == 0xffu) // infinity or NaN
		{
			return static_cast<u16>(sign | 0x7c00u | (mantissa != 0 ? 0x200u : 0u));
		}
		if (exponent >= 31)
		{
			return static_cast<u16>(sign | 0x7c00u);
		}

		if (exponent <= 0)
		{
			if (exponent < -10)
			{
				return static_cast<u16>(sign);
			}

			mantissa |= 0x800000u; // a subnormal half: shift the implicit one in
			const u32 shift = static_cast<u32>(14 - exponent);
			const u32 half = mantissa >> shift;
			const u32 remainder = mantissa & ((1u << shift) - 1u);
			const u32 halfway = 1u << (shift - 1u);

			return static_cast<u16>(sign |
				(half + ((remainder > halfway || (remainder == halfway && (half & 1u))) ? 1u : 0u)));
		}

		u32 half = sign | (static_cast<u32>(exponent) << 10) | (mantissa >> 13);
		const u32 remainder = mantissa & 0x1fffu;
		// may carry into the exponent
		half += (remainder > 0x1000u || (remainder == 0x1000u && (half & 1u))) ? 1u : 0u;

		return static_cast<u16>(half);
	}
} // namespace core
