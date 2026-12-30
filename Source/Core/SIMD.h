// Source/Core/SIMD.h
// A small 4-wide float vector (Float4) with one backend chosen at compile time.
// Math.h builds its matrix, point, sphere and frustum functions on it.
//
// Backends:
//   - SSE2, SSE4.1 or AVX2 on x86-64.
//   - NEON on ARM64 (Android, OpenHarmony/HarmonyOS, Apple silicon, Windows on ARM).
//   - Plain scalar code anywhere else.
//
// Exactness:
//   - Only operations that every backend has are here.
//   - There is no fused multiply-add, so each backend sums in the scalar code's order.
//   - Results are bit-identical unless the compiler fuses the scalar code (IS_BITWISE_EXACT, see Docs/Modules/Core.md).

#pragma once

#include <cmath>

#include "Core/BasicTypes.h"

// ---------------------------------------------------------------------------------------------------------------- backend
// PRISMLAB_SIMD_FORCE_SCALAR=1 selects the scalar backend on any CPU (used by the tests to cover the fallback).
#if defined(PRISMLAB_SIMD_FORCE_SCALAR) && PRISMLAB_SIMD_FORCE_SCALAR
#define PRISMLAB_SIMD_LEVEL_VALUE 0
#elif defined(__AVX2__)
#define PRISMLAB_SIMD_LEVEL_VALUE 3
#elif defined(__SSE4_1__) || defined(__AVX__)
#define PRISMLAB_SIMD_LEVEL_VALUE 2
#elif defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define PRISMLAB_SIMD_LEVEL_VALUE 1
#elif (defined(__aarch64__) || defined(_M_ARM64)) && (defined(__ARM_NEON) || defined(_M_ARM64))
#define PRISMLAB_SIMD_LEVEL_VALUE 4
#else
#define PRISMLAB_SIMD_LEVEL_VALUE 0
#endif

#if PRISMLAB_SIMD_LEVEL_VALUE >= 1 && PRISMLAB_SIMD_LEVEL_VALUE <= 3
#define PRISMLAB_SIMD_X86 1
#include <immintrin.h>
#elif PRISMLAB_SIMD_LEVEL_VALUE == 4
#define PRISMLAB_SIMD_NEON 1
#include <arm_neon.h>
#endif

// 8 lanes at once for the long streaming loops (needs AVX; AVX2 implies it).
#if defined(PRISMLAB_SIMD_X86) && defined(__AVX__)
#define PRISMLAB_SIMD_HAS_AVX 1
#endif

namespace core::simd
{
	enum class Level : u8
	{
		SCALAR = 0,
		SSE2 = 1,
		SSE4_1 = 2,
		AVX2 = 3,
		NEON = 4,
	};

	inline constexpr Level ACTIVE_LEVEL = static_cast<Level>(PRISMLAB_SIMD_LEVEL_VALUE);

#ifdef PRISMLAB_SIMD_HAS_AVX
	// lanes the streaming batch loops (CullSpheres) process per step
	inline constexpr u32 STREAM_WIDTH = 8;
#else
	inline constexpr u32 STREAM_WIDTH = 4;
#endif

// True when a multiply-add written as `a * b + c` may be fused by the compiler for the scalar reference (then results can
// differ from the vector code by an ULP or two; otherwise they are bit-identical). x86 without FMA never fuses.
#if defined(PRISMLAB_SIMD_X86) && !defined(__FMA__) && !(defined(_MSC_VER) && !defined(__clang__) && defined(__AVX2__))
	inline constexpr bool IS_BITWISE_EXACT = true;
#else
	inline constexpr bool IS_BITWISE_EXACT = false;
#endif

	inline const char* LevelName(Level level)
	{
		switch (level)
		{
			case Level::SSE2: return "SSE2";
			case Level::SSE4_1: return "SSE4.1";
			case Level::AVX2: return "AVX2";
			case Level::NEON: return "NEON";
			case Level::SCALAR: break;
		}

		return "scalar";
	}

// ---------------------------------------------------------------------------------------------------------------- Float4
#if defined(PRISMLAB_SIMD_X86)

	struct Float4
	{
		__m128 m_Native;
	};

	inline Float4 Load(const f32* values) // unaligned
	{
		return { _mm_loadu_ps(values) };
	}

	inline void Store(f32* values, Float4 v)
	{
		_mm_storeu_ps(values, v.m_Native);
	}

	inline Float4 Splat(f32 value)
	{
		return { _mm_set1_ps(value) };
	}

	inline Float4 Zero()
	{
		return { _mm_setzero_ps() };
	}

	inline Float4 Set(f32 a, f32 b, f32 c, f32 d) // lane 0 = a
	{
		return { _mm_set_ps(d, c, b, a) };
	}

	inline Float4 Add(Float4 a, Float4 b)
	{
		return { _mm_add_ps(a.m_Native, b.m_Native) };
	}

	inline Float4 Sub(Float4 a, Float4 b)
	{
		return { _mm_sub_ps(a.m_Native, b.m_Native) };
	}

	inline Float4 Mul(Float4 a, Float4 b)
	{
		return { _mm_mul_ps(a.m_Native, b.m_Native) };
	}

	inline Float4 Min(Float4 a, Float4 b)
	{
		return { _mm_min_ps(a.m_Native, b.m_Native) };
	}

	inline Float4 Max(Float4 a, Float4 b)
	{
		return { _mm_max_ps(a.m_Native, b.m_Native) };
	}

	inline Float4 Sqrt(Float4 a)
	{
		return { _mm_sqrt_ps(a.m_Native) };
	}

	inline Float4 Abs(Float4 a)
	{
		return { _mm_andnot_ps(_mm_set1_ps(-0.0f), a.m_Native) };
	}

	// Lane masks: all bits set where true. NaN compares false (same as the scalar operators).
	inline Float4 GreaterEqual(Float4 a, Float4 b)
	{
		return { _mm_cmpge_ps(a.m_Native, b.m_Native) };
	}

	inline Float4 Greater(Float4 a, Float4 b)
	{
		return { _mm_cmpgt_ps(a.m_Native, b.m_Native) };
	}

	inline Float4 Less(Float4 a, Float4 b)
	{
		return { _mm_cmplt_ps(a.m_Native, b.m_Native) };
	}

	inline Float4 And(Float4 a, Float4 b)
	{
		return { _mm_and_ps(a.m_Native, b.m_Native) };
	}

	inline u32 MoveMask(Float4 mask) // bit i = lane i
	{
		return static_cast<u32>(_mm_movemask_ps(mask.m_Native));
	}

	// Per lane: mask ? whenTrue : whenFalse.
	inline Float4 Select(Float4 mask, Float4 whenTrue, Float4 whenFalse)
	{
#if PRISMLAB_SIMD_LEVEL_VALUE >= 2
		return { _mm_blendv_ps(whenFalse.m_Native, whenTrue.m_Native, mask.m_Native) };
#else
		return
		{
			_mm_or_ps
			(
				_mm_and_ps(mask.m_Native, whenTrue.m_Native),
				_mm_andnot_ps(mask.m_Native, whenFalse.m_Native)
			),
		};
#endif
	}

	// Rows in, columns out: out0 = (r0[0], r1[0], r2[0], r3[0]) and so on.
	inline void Transpose4x4(Float4& r0, Float4& r1, Float4& r2, Float4& r3)
	{
		_MM_TRANSPOSE4_PS(r0.m_Native, r1.m_Native, r2.m_Native, r3.m_Native);
	}

#elif defined(PRISMLAB_SIMD_NEON)

	struct Float4
	{
		float32x4_t m_Native;
	};

	inline Float4 Load(const f32* values)
	{
		return { vld1q_f32(values) };
	}

	inline void Store(f32* values, Float4 v)
	{
		vst1q_f32(values, v.m_Native);
	}

	inline Float4 Splat(f32 value)
	{
		return { vdupq_n_f32(value) };
	}

	inline Float4 Zero()
	{
		return { vdupq_n_f32(0.0f) };
	}

	inline Float4 Set(f32 a, f32 b, f32 c, f32 d)
	{
		const f32 lanes[4] = { a, b, c, d };

		return { vld1q_f32(lanes) };
	}

	inline Float4 Add(Float4 a, Float4 b)
	{
		return { vaddq_f32(a.m_Native, b.m_Native) };
	}

	inline Float4 Sub(Float4 a, Float4 b)
	{
		return { vsubq_f32(a.m_Native, b.m_Native) };
	}

	inline Float4 Mul(Float4 a, Float4 b)
	{
		return { vmulq_f32(a.m_Native, b.m_Native) };
	}

	// The x86 min/max return the second operand when either is NaN; vminq/vmaxq propagate NaN. Inputs here are finite.
	inline Float4 Min(Float4 a, Float4 b)
	{
		return { vminq_f32(a.m_Native, b.m_Native) };
	}

	inline Float4 Max(Float4 a, Float4 b)
	{
		return { vmaxq_f32(a.m_Native, b.m_Native) };
	}

	inline Float4 Sqrt(Float4 a)
	{
		return { vsqrtq_f32(a.m_Native) };
	}

	inline Float4 Abs(Float4 a)
	{
		return { vabsq_f32(a.m_Native) };
	}

	inline Float4 GreaterEqual(Float4 a, Float4 b)
	{
		return { vreinterpretq_f32_u32(vcgeq_f32(a.m_Native, b.m_Native)) };
	}

	inline Float4 Greater(Float4 a, Float4 b)
	{
		return { vreinterpretq_f32_u32(vcgtq_f32(a.m_Native, b.m_Native)) };
	}

	inline Float4 Less(Float4 a, Float4 b)
	{
		return { vreinterpretq_f32_u32(vcltq_f32(a.m_Native, b.m_Native)) };
	}

	inline Float4 And(Float4 a, Float4 b)
	{
		return
		{
			vreinterpretq_f32_u32
			(
				vandq_u32(vreinterpretq_u32_f32(a.m_Native), vreinterpretq_u32_f32(b.m_Native))
			),
		};
	}

	inline u32 MoveMask(Float4 mask)
	{
		// 1 where the lane is all ones
		const uint32x4_t bits = vshrq_n_u32(vreinterpretq_u32_f32(mask.m_Native), 31);

		// Loaded from an array: MSVC declares the NEON vector types as unions, so a brace list of lanes does not compile.
		const u32 weightLanes[4] = { 1u, 2u, 4u, 8u };
		const uint32x4_t weights = vld1q_u32(weightLanes);

		return vaddvq_u32(vmulq_u32(bits, weights));
	}

	inline Float4 Select(Float4 mask, Float4 whenTrue, Float4 whenFalse)
	{
		return
		{
			vbslq_f32(vreinterpretq_u32_f32(mask.m_Native), whenTrue.m_Native, whenFalse.m_Native),
		};
	}

	inline void Transpose4x4(Float4& r0, Float4& r1, Float4& r2, Float4& r3)
	{
		const float32x4_t t0 = vtrn1q_f32(r0.m_Native, r1.m_Native); // r0[0] r1[0] r0[2] r1[2]
		const float32x4_t t1 = vtrn2q_f32(r0.m_Native, r1.m_Native); // r0[1] r1[1] r0[3] r1[3]
		const float32x4_t t2 = vtrn1q_f32(r2.m_Native, r3.m_Native);
		const float32x4_t t3 = vtrn2q_f32(r2.m_Native, r3.m_Native);
		r0.m_Native = vreinterpretq_f32_f64(vzip1q_f64(vreinterpretq_f64_f32(t0), vreinterpretq_f64_f32(t2)));

		r1.m_Native = vreinterpretq_f32_f64(vzip1q_f64(vreinterpretq_f64_f32(t1), vreinterpretq_f64_f32(t3)));

		r2.m_Native = vreinterpretq_f32_f64(vzip2q_f64(vreinterpretq_f64_f32(t0), vreinterpretq_f64_f32(t2)));

		r3.m_Native = vreinterpretq_f32_f64(vzip2q_f64(vreinterpretq_f64_f32(t1), vreinterpretq_f64_f32(t3)));
	}

#else // scalar backend

	struct Float4
	{
		f32 m_Lanes[4];
	};

	inline Float4 Load(const f32* values)
	{
		return
		{
			{ values[0], values[1], values[2], values[3] },
		};
	}

	inline void Store(f32* values, Float4 v)
	{
		for (u32 i = 0; i < 4; ++i)
		{
			values[i] = v.m_Lanes[i];
		}
	}

	inline Float4 Splat(f32 value)
	{
		return
		{
			{ value, value, value, value },
		};
	}

	inline Float4 Zero()
	{
		return Splat(0.0f);
	}

	inline Float4 Set(f32 a, f32 b, f32 c, f32 d)
	{
		return
		{
			{ a, b, c, d },
		};
	}

	namespace scalar_backend
	{
		template <typename Operation>
		inline Float4 PerLane(Float4 a, Float4 b, Operation operation)
		{
			Float4 out;

			for (u32 i = 0; i < 4; ++i)
			{
				out.m_Lanes[i] = operation(a.m_Lanes[i], b.m_Lanes[i]);
			}

			return out;
		}
	}  // namespace scalar_backend

	inline Float4 Add(Float4 a, Float4 b)
	{
		return scalar_backend::PerLane
		(
			a,
			b,
			[](f32 x, f32 y)
			{
				return x + y;
			}
		);
	}

	inline Float4 Sub(Float4 a, Float4 b)
	{
		return scalar_backend::PerLane
		(
			a,
			b,
			[](f32 x, f32 y)
			{
				return x - y;
			}
		);
	}

	inline Float4 Mul(Float4 a, Float4 b)
	{
		return scalar_backend::PerLane
		(
			a,
			b,
			[](f32 x, f32 y)
			{
				return x * y;
			}
		);
	}

	inline Float4 Min(Float4 a, Float4 b)  // x86 rule: the second operand when unordered
	{
		return scalar_backend::PerLane
		(
			a,
			b,
			[](f32 x, f32 y)
			{
				return x < y ? x : y;
			}
		);
	}

	inline Float4 Max(Float4 a, Float4 b)
	{
		return scalar_backend::PerLane
		(
			a,
			b,
			[](f32 x, f32 y)
			{
				return x > y ? x : y;
			}
		);
	}

	inline Float4 Sqrt(Float4 a)
	{
		return scalar_backend::PerLane
		(
			a,
			a,
			[](f32 x, f32)
			{
				return std::sqrt(x);
			}
		);
	}

	inline Float4 Abs(Float4 a)
	{
		return scalar_backend::PerLane
		(
			a,
			a,
			[](f32 x, f32)
			{
				return std::fabs(x); // clears the sign bit of -0 too, like the vector backends
			}
		);
	}

// A mask lane is 1.0f (true) or 0.0f (false) here; only And, MoveMask and Select read it.
	inline Float4 GreaterEqual(Float4 a, Float4 b)
	{
		return scalar_backend::PerLane
		(
			a,
			b,
			[](f32 x, f32 y)
			{
				return x >= y ? 1.0f : 0.0f;
			}
		);
	}

	inline Float4 Greater(Float4 a, Float4 b)
	{
		return scalar_backend::PerLane
		(
			a,
			b,
			[](f32 x, f32 y)
			{
				return x > y ? 1.0f : 0.0f;
			}
		);
	}

	inline Float4 Less(Float4 a, Float4 b)
	{
		return scalar_backend::PerLane
		(
			a,
			b,
			[](f32 x, f32 y)
			{
				return x < y ? 1.0f : 0.0f;
			}
		);
	}

	inline Float4 And(Float4 a, Float4 b)
	{
		return scalar_backend::PerLane
		(
			a,
			b,
			[](f32 x, f32 y)
			{
				return (x != 0.0f && y != 0.0f) ? 1.0f : 0.0f;
			}
		);
	}

	inline u32 MoveMask(Float4 mask)
	{
		u32 bits = 0;

		for (u32 i = 0; i < 4; ++i)
		{
			bits |= (mask.m_Lanes[i] != 0.0f ? 1u : 0u) << i;
		}

		return bits;
	}

	inline Float4 Select(Float4 mask, Float4 whenTrue, Float4 whenFalse)
	{
		Float4 out;

		for (u32 i = 0; i < 4; ++i)
		{
			out.m_Lanes[i] = mask.m_Lanes[i] != 0.0f ? whenTrue.m_Lanes[i] : whenFalse.m_Lanes[i];
		}

		return out;
	}

	inline void Transpose4x4(Float4& r0, Float4& r1, Float4& r2, Float4& r3)
	{
		Float4* rows[4] = { &r0, &r1, &r2, &r3 };
		f32 values[4][4];

		for (u32 row = 0; row < 4; ++row)
		{
			Store(values[row], *rows[row]);
		}

		for (u32 column = 0; column < 4; ++column)
		{
			*rows[column] = Set(values[0][column], values[1][column], values[2][column], values[3][column]);
		}
	}

#endif // backend

	// ---------------------------------------------------------------------------------------------------------------- helpers
	// Lane `index` as a float (index 0..3). Use for the occasional horizontal step, not inside an inner loop.
	inline f32 GetLane(Float4 v, u32 index)
	{
		f32 lanes[4];
		Store(lanes, v);

		return lanes[index];
	}

	// out[i] = ((c0[i] * s0 + c1[i] * s1) + c2[i] * s2) + c3[i] * s3, with the columns given as vectors: the matrix-times-vector
	// product of a matrix stored as rows after Transpose4x4. The fixed summation order is the scalar code's order.
	inline Float4 DotColumns(Float4 c0, Float4 c1, Float4 c2, Float4 c3, Float4 s0, Float4 s1, Float4 s2, Float4 s3)
	{
		return Add(Add(Add(Mul(c0, s0), Mul(c1, s1)), Mul(c2, s2)), Mul(c3, s3));
	}
} // namespace core::simd
