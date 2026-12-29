// Source/Core/Tests/SRGBConversionTests.cpp
// LinearToSRGB8 against an exact double-precision sRGB encode: endpoints, clamping, monotony, and the worst and mean error
// over a million linear values, with a dense share below the linear segment of the curve (0.0031308) where the encode is
// steepest. The measured errors are printed so a change of the table size can be judged by number.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "doctest/doctest.h"

#include "Core/SRGBConversion.h"

namespace
{
	constexpr u32 SAMPLE_COUNT = 1000000;
	constexpr f64 CHANNEL_MAX = 255.0;
	constexpr f64 LINEAR_SEGMENT_END = 0.0031308; // the sRGB curve is a straight line below this linear value
	constexpr f64 LINEAR_SEGMENT_SLOPE = 12.92;
	constexpr f64 CURVE_SCALE = 1.055;
	constexpr f64 CURVE_OFFSET = 0.055;
	constexpr f64 CURVE_EXPONENT = 2.4;

	// The encode table of LinearToSRGB8 has 4096 steps, looked up at the nearest entry.
	//
	// Error bound:
	//   - The input is off by at most half a step (1 / 8192).
	//   - The encode is steepest on the linear segment: 12.92 * 255 = 3294.6 codes per unit.
	//   - So that half step moves the exact value by at most 3294.6 / 8192 = 0.402 codes.
	//   - The table entry itself is the exact value rounded to a whole code, which adds at most 0.5.
	//   - Together the table is within 0.902 codes of the exact real-valued encode.
	//   - 0.91 leaves room for the float arithmetic that built the table.
	constexpr f64 MAX_ERROR_CODES = 0.91;
	// Rounding the exact value to a whole code costs up to another 0.5, and codes are whole numbers: at most one code apart.
	constexpr i32 MAX_CODE_DIFFERENCE = 1;

	f64 ExactEncodeCodes(f64 linear)
	{
		const f64 clamped = std::clamp(linear, 0.0, 1.0);
		const f64 encoded = clamped <= LINEAR_SEGMENT_END
			? clamped * LINEAR_SEGMENT_SLOPE
			: CURVE_SCALE * std::pow(clamped, 1.0 / CURVE_EXPONENT) - CURVE_OFFSET;

		return std::clamp(encoded, 0.0, 1.0) * CHANNEL_MAX;
	}

	// The i-th of SAMPLE_COUNT values: the first half sweeps twice the linear segment, the second half sweeps 0..1.
	f64 SampleValue(u32 index)
	{
		const u32 half = SAMPLE_COUNT / 2;

		if (index < half)
		{
			return 2.0 * LINEAR_SEGMENT_END * static_cast<f64>(index) / static_cast<f64>(half);
		}

		return static_cast<f64>(index - half) / static_cast<f64>(SAMPLE_COUNT - half - 1);
	}
} // namespace

TEST_CASE("LinearToSRGB8EndpointsAndClamping")
{
	CHECK(core::LinearToSRGB8(0.0f) == 0);
	CHECK(core::LinearToSRGB8(1.0f) == 255);
	CHECK(core::LinearToSRGB8(-0.5f) == 0);
	CHECK(core::LinearToSRGB8(2.0f) == 255);
}

TEST_CASE("LinearToSRGB8NeverDecreases")
{
	u32 previous = 0;
	u32 decreases = 0;

	for (u32 i = 0; i < SAMPLE_COUNT; ++i)
	{
		const f64 linear = static_cast<f64>(i) / static_cast<f64>(SAMPLE_COUNT - 1);
		const u32 code = core::LinearToSRGB8(static_cast<f32>(linear));
		decreases += code < previous ? 1u : 0u;
		previous = code;
	}

	CHECK(decreases == 0u);
	CHECK(previous == 255u);
}

TEST_CASE("LinearToSRGB8ErrorAgainstExactEncode")
{
	f64 maxError = 0.0;
	f64 errorSum = 0.0;
	i32 maxCodeDifference = 0;
	u32 belowSegmentCount = 0;
	f64 belowSegmentMaxError = 0.0;

	for (u32 i = 0; i < SAMPLE_COUNT; ++i)
	{
		const f32 linear = static_cast<f32>(SampleValue(i));
		const f64 exact = ExactEncodeCodes(static_cast<f64>(linear));
		const i32 code = core::LinearToSRGB8(linear);
		const f64 error = std::fabs(static_cast<f64>(code) - exact);
		const i32 codeDifference = std::abs(code - static_cast<i32>(std::lround(exact)));
		maxError = std::max(maxError, error);
		errorSum += error;
		maxCodeDifference = std::max(maxCodeDifference, codeDifference);

		if (static_cast<f64>(linear) < LINEAR_SEGMENT_END)
		{
			++belowSegmentCount;
			belowSegmentMaxError = std::max(belowSegmentMaxError, error);
		}
	}

	std::printf
	(
		"LinearToSRGB8 over %u values: max error %.4f codes, mean error %.4f codes, max difference of whole codes %d;\n"
		"below %.7f (%u values): max error %.4f codes\n",
		SAMPLE_COUNT,
		maxError,
		errorSum / static_cast<f64>(SAMPLE_COUNT),
		maxCodeDifference,
		LINEAR_SEGMENT_END,
		belowSegmentCount,
		belowSegmentMaxError
	);

	CHECK(belowSegmentCount > 0u);
	CHECK(maxError <= MAX_ERROR_CODES);
	CHECK(maxCodeDifference <= MAX_CODE_DIFFERENCE);
}
