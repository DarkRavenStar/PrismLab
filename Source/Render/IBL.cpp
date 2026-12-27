// Source/Render/IBL.cpp
// CPU construction of the image based lighting data; see IBL.h.

#include "IBL.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <utility>

#include "ImageDecode.h"

#include "Core/Log.h"
#include "Core/SIMD.h"
#include "Jobs/JobSystem.h"
#include "Platform/FileRead.h"

namespace
{

	constexpr f32 TWO_PI = 2.0f * core::PI;

	f32 Saturate(f32 value)
	{
		return std::fmin(std::fmax(value, 0.0f), 1.0f);
	}

	f32 SmoothStep(f32 low, f32 high, f32 value)
	{
		const f32 t = Saturate((value - low) / (high - low));

		return t * t * (3.0f - 2.0f * t);
	}

	core::Vec3 Mix(core::Vec3 a, core::Vec3 b, f32 t)
	{
		return a * (1.0f - t) + b * t;
	}

	// Van der Corput radical inverse in base 2: with i / n it forms the Hammersley set, the low-discrepancy samples of the
	// importance sampling (deterministic, so both backends get the same bytes).
	f32 RadicalInverse(u32 bits)
	{
		bits = (bits << 16u) | (bits >> 16u);
		bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
		bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
		bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
		bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);

		return static_cast<f32>(bits) * 2.3283064365386963e-10f;
	}

	// The half vector of the GGX distribution for sample (u1, u2) around the +Z axis, in tangent space.
	core::Vec3 ImportanceSampleGgx(f32 u1, f32 u2, f32 alpha)
	{
		const f32 phi = TWO_PI * u1;
		const f32 cosTheta = std::sqrt((1.0f - u2) / (1.0f + (alpha * alpha - 1.0f) * u2));
		const f32 sinTheta = std::sqrt(std::fmax(0.0f, 1.0f - cosTheta * cosTheta));

		return
		{
			.x = sinTheta * std::cos(phi),
			.y = sinTheta * std::sin(phi),
			.z = cosTheta,
		};
	}

	// A tangent frame around `normal`: tangent and bitangent out.
	void TangentFrame(core::Vec3 normal, core::Vec3& tangent, core::Vec3& bitangent)
	{
		const core::Vec3 up = std::fabs(normal.y) < 0.999f
			? core::Vec3
			{
				.x = 0.0f,
				.y = 1.0f,
				.z = 0.0f,
			}
			: core::Vec3
			{
				.x = 1.0f,
				.y = 0.0f,
				.z = 0.0f,
			};

		tangent = Normalize(Cross(up, normal));
		bitangent = Cross(normal, tangent);
	}

	void StoreTexel(std::vector<f32>& texels, u64 index, core::Vec3 value)
	{
		texels[index * 4 + 0] = value.x;
		texels[index * 4 + 1] = value.y;
		texels[index * 4 + 2] = value.z;
		texels[index * 4 + 3] = 1.0f;
	}

	// Face and texel of a direction on a cube of `size`: the inverse of CubeDirection.
	void CubeTexelFromDirection(core::Vec3 direction, u32 size, u32& face, u32& column, u32& row)
	{
		const f32 ax = std::fabs(direction.x);
		const f32 ay = std::fabs(direction.y);
		const f32 az = std::fabs(direction.z);
		f32 u = 0.0f;
		f32 v = 0.0f;
		f32 major = 0.0f;

		if (ax >= ay && ax >= az)
		{
			major = ax;
			face = direction.x > 0.0f ? 0 : 1;
			u = direction.x > 0.0f ? -direction.z : direction.z;
			v = -direction.y;
		}
		else if (ay >= az)
		{
			major = ay;
			face = direction.y > 0.0f ? 2 : 3;
			u = direction.x;
			v = direction.y > 0.0f ? direction.z : -direction.z;
		}
		else
		{
			major = az;
			face = direction.z > 0.0f ? 4 : 5;
			u = direction.z > 0.0f ? direction.x : -direction.x;
			v = -direction.y;
		}

		const f32 fu = (u / major) * 0.5f + 0.5f;
		const f32 fv = (v / major) * 0.5f + 0.5f;
		const f32 last = static_cast<f32>(size - 1);
		column = static_cast<u32>(std::fmin(std::fmax(fu * static_cast<f32>(size), 0.0f), last));

		row = static_cast<u32>(std::fmin(std::fmax(fv * static_cast<f32>(size), 0.0f), last));
	}

	core::Vec3 ReadTexel(const std::vector<f32>& texels, u64 index)
	{
		return
		{
			.x = texels[index * 4],
			.y = texels[index * 4 + 1],
			.z = texels[index * 4 + 2],
		};
	}

	// One texel as r, g, b, a in the four lanes (alpha rides along and is never read).
	core::simd::Float4 LoadTexel(const f32* texels, u64 index)
	{
		return core::simd::Load(texels + index * 4);
	}

	// Solid angle of one texel of a cube of `size` (u, v in -1..1 on the face plane).
	f32 TexelSolidAngle(u32 column, u32 row, u32 size)
	{
		const f32 inverse = 1.0f / static_cast<f32>(size);
		const f32 u = 2.0f * (static_cast<f32>(column) + 0.5f) * inverse - 1.0f;
		const f32 v = 2.0f * (static_cast<f32>(row) + 0.5f) * inverse - 1.0f;
		const f32 area = 4.0f * inverse * inverse;

		return area / std::pow(1.0f + u * u + v * v, 1.5f);
	}

	// One cube level as a view: `size` x `size` RGBA texels per face, face-major.
	struct CubeLevel
	{
		const f32* m_Texels = nullptr;
		u32 m_Size = 0;
	};

	// The source cube and its box-filtered smaller levels, for filtered importance sampling: a GGX sample whose lobe covers many source
	// texels reads a coarser level, so a few very bright texels (a window, the sun) cannot make single samples flash.
	// Levels 1 and up live in one contiguous buffer, each half the edge of the one before.
	struct SourceMips
	{
		std::vector<f32> m_Storage;
		std::vector<CubeLevel> m_Levels; // level 0 is the source itself

		u32 LevelCount() const
		{
			return static_cast<u32>(m_Levels.size());
		}

		const CubeLevel& Level(u32 level) const
		{
			return m_Levels[level];
		}
	};

	u64 CubeFloatCount(u32 size)
	{
		return static_cast<u64>(render::CUBE_FACE_COUNT) * size * size * 4;
	}

	// Averages 2 x 2 texels of two source rows into one row of `count` texels; alpha stays 1.
	void DownsampleRow(
		const f32* PRISMLAB_RESTRICT row0,
		const f32* PRISMLAB_RESTRICT row1,
		f32* PRISMLAB_RESTRICT destination,
		u32 count
	)
	{
		const core::simd::Float4 quarter = core::simd::Splat(0.25f);

		for (u32 column = 0; column < count; ++column)
		{
			const u32 offset = column * 8; // two source texels of 4 floats
			core::simd::Float4 sum = core::simd::Load(row0 + offset);
			sum = core::simd::Add(sum, core::simd::Load(row0 + offset + 4));
			sum = core::simd::Add(sum, core::simd::Load(row1 + offset));
			sum = core::simd::Add(sum, core::simd::Load(row1 + offset + 4));
			core::simd::Store(destination + column * 4, core::simd::Mul(sum, quarter));
			destination[column * 4 + 3] = 1.0f;
		}
	}

	// The levels 1 and up of one face, each from the level before.
	void BuildFaceMipChain(SourceMips& mips, u32 face)
	{
		f32* levelBase = mips.m_Storage.data();

		for (u32 level = 1; level < mips.LevelCount(); ++level)
		{
			const CubeLevel& from = mips.m_Levels[level - 1];
			const CubeLevel& to = mips.m_Levels[level];
			const u64 fromRowFloats = static_cast<u64>(from.m_Size) * 4;
			const u64 toRowFloats = static_cast<u64>(to.m_Size) * 4;
			const f32* sourceRow = from.m_Texels + face * from.m_Size * fromRowFloats;
			f32* destinationRow = levelBase + face * to.m_Size * toRowFloats;
			levelBase += CubeFloatCount(to.m_Size);

			for (u32 row = 0; row < to.m_Size; ++row)
			{
				DownsampleRow(sourceRow, sourceRow + fromRowFloats, destinationRow, to.m_Size);

				sourceRow += fromRowFloats * 2;
				destinationRow += toRowFloats;
			}
		}
	}

	// Every face of every level depends on the same face of the level before only, so one job builds the whole chain of a face.
	void BuildSourceMips(const render::EnvironmentCube& source, SourceMips& mips, jobs::JobSystem* jobSystem)
	{
		mips.m_Levels.clear();
		mips.m_Levels.push_back({ .m_Texels = source.m_Rgba.data(), .m_Size = source.m_Size });
		u64 totalFloats = 0;

		for (u32 size = source.m_Size; size > 1;)
		{
			size /= 2;
			totalFloats += CubeFloatCount(size);
		}

		mips.m_Storage.assign(totalFloats, 1.0f);
		f32* cursor = mips.m_Storage.data();

		for (u32 size = source.m_Size; size > 1;)
		{
			size /= 2;
			mips.m_Levels.push_back({ .m_Texels = cursor, .m_Size = size });
			cursor += CubeFloatCount(size);
		}

		const auto buildFaces = [&](u32 begin, u32 end, u32 chunk)
		{
			MARK_UNUSED(chunk);

			for (u32 face = begin; face < end; ++face)
			{
				BuildFaceMipChain(mips, face);
			}
		};

		jobs::ParallelFor(jobSystem, "IBLSourceMips", render::CUBE_FACE_COUNT, 1, buildFaces);
	}

	// Nearest texel of a level along `direction`.
	core::simd::Float4 SampleLevel(const CubeLevel& cube, core::Vec3 direction)
	{
		u32 face = 0;
		u32 column = 0;
		u32 row = 0;
		CubeTexelFromDirection(direction, cube.m_Size, face, column, row);

		return LoadTexel(cube.m_Texels, (static_cast<u64>(face) * cube.m_Size + row) * cube.m_Size + column);
	}

	// Radiance along `direction` at fractional source level `level` (linear between the two nearest levels).
	core::simd::Float4 SampleSourceMips(const SourceMips& mips, f32 level, core::Vec3 direction)
	{
		const f32 clamped = std::fmin(std::fmax(level, 0.0f), static_cast<f32>(mips.LevelCount() - 1));

		const u32 lower = static_cast<u32>(clamped);
		const u32 upper = std::min(lower + 1, mips.LevelCount() - 1);
		const f32 fraction = clamped - static_cast<f32>(lower);
		const core::simd::Float4 near = SampleLevel(mips.Level(lower), direction);

		if (!(fraction > 0.0f && upper != lower))
		{
			return near;
		}

		const core::simd::Float4 far = SampleLevel(mips.Level(upper), direction);

		return core::simd::Add
		(
			core::simd::Mul(near, core::simd::Splat(1.0f - fraction)),
			core::simd::Mul(far, core::simd::Splat(fraction))
		);
	}

	// One filtered specular texel: GGX importance samples around `normal` (N = V = R), weighted by N.L, from the source mips.
	core::simd::Float4 PrefilterTexel(
		const SourceMips& source,
		core::Vec3 normal,
		u32 sampleCount,
		f32 alpha,
		f32 sourceTexelSolidAngle
	)
	{
		const f32 alphaSquared = alpha * alpha;
		core::Vec3 tangent;
		core::Vec3 bitangent;
		TangentFrame(normal, tangent, bitangent);
		core::simd::Float4 sum = core::simd::Zero();
		f32 weight = 0.0f;

		for (u32 i = 0; i < sampleCount; ++i)
		{
			const core::Vec3 h =
				ImportanceSampleGgx((static_cast<f32>(i) + 0.5f) / static_cast<f32>(sampleCount), RadicalInverse(i), alpha);

			const core::Vec3 half = tangent * h.x + bitangent * h.y + normal * h.z;
			const core::Vec3 light = half * (2.0f * Dot(normal, half)) - normal;
			const f32 normalDotLight = Dot(normal, light);

			if (!(normalDotLight > 0.0f)) // also skips a NaN
			{
				continue;
			}

			// Filtered importance sampling (GPU Gems 3, chapter 20): the sample stands for 1 / (N * pdf)
			// steradians; the GGX pdf with N = V = R is D / 4.
			f32 level = 0.0f;

			if (alphaSquared > 0.0f)
			{
				const f32 denominator = h.z * h.z * (alphaSquared - 1.0f) + 1.0f;
				const f32 pdf = alphaSquared / (core::PI * denominator * denominator) * 0.25f;
				const f32 sampleSolidAngle = 1.0f / (static_cast<f32>(sampleCount) * pdf + 1e-4f);

				level = 0.5f * std::log2(sampleSolidAngle / sourceTexelSolidAngle) +
					1.0f;
			}

			sum = core::simd::Add
			(
				sum,
				core::simd::Mul(SampleSourceMips(source, level, light), core::simd::Splat(normalDotLight))
			);

			weight += normalDotLight;
		}

		return weight > 0.0f
			? core::simd::Mul(sum, core::simd::Splat(1.0f / weight))
			: SampleLevel(source.Level(0), normal);
	}

	// Rows of a face (or of the BRDF table) one parallel job takes at least: a row of a 128 texel mip with 96 samples is some
	// 100 microseconds of work, so a few rows per job keep the fan-out cost small without starving the workers.
	constexpr u32 ROWS_PER_JOB = 2;

	// One filtered specular mip: for every texel, GGX importance samples around the reflection direction (N = V = R).
	// Every texel depends on the source only, so the (face, row) lines run as parallel jobs; each writes its own texels and the
	// result is the same bytes for any thread count.
	void PrefilterMip(
		const SourceMips& source,
		f32 roughness,
		u32 size,
		u32 sampleCount,
		f32* destination,
		jobs::JobSystem* jobSystem
	)
	{
		const f32 alpha = roughness * roughness;
		// Solid angle of one texel of the source: the sphere over six faces of size x size texels (a mean over the face).
		const f32 sourceTexelSolidAngle = 4.0f * core::PI /
			(static_cast<f32>(render::CUBE_FACE_COUNT) * static_cast<f32>(source.Level(0).m_Size) *
			 static_cast<f32>(source.Level(0).m_Size));

		const auto filterLines = [&](u32 begin, u32 end, u32 chunk)
		{
			MARK_UNUSED(chunk);

			for (u32 line = begin; line < end; ++line)
			{
				const u32 face = line / size;
				const u32 row = line % size;

				for (u32 column = 0; column < size; ++column)
				{
					const core::Vec3 normal = render::CubeDirection(face, column, row, size);
					const core::simd::Float4 value = PrefilterTexel(source, normal, sampleCount, alpha, sourceTexelSolidAngle);

					const u64 index = (static_cast<u64>(face) * size + row) * size + column;
					core::simd::Store(destination + index * 4, value);
					destination[index * 4 + 3] = 1.0f;
				}
			}
		};

		jobs::ParallelFor(jobSystem, "IBLPrefilterMip", render::CUBE_FACE_COUNT * size, ROWS_PER_JOB, filterLines);
	}

	// Split-sum environment BRDF for one (NdotV, roughness): the scale and bias applied to F0.
	void IntegrateBRDF(f32 normalDotView, f32 roughness, u32 sampleCount, f32& scale, f32& bias)
	{
		const core::Vec3 view =
		{
			.x = std::sqrt(1.0f - normalDotView * normalDotView),
			.y = 0.0f,
			.z = normalDotView,
		};

		const f32 alpha = roughness * roughness;
		const f32 k = alpha * 0.5f; // Smith-Schlick-GGX k for image based lighting
		f32 sumScale = 0.0f;
		f32 sumBias = 0.0f;

		for (u32 i = 0; i < sampleCount; ++i)
		{
			const core::Vec3 h =
				ImportanceSampleGgx((static_cast<f32>(i) + 0.5f) / static_cast<f32>(sampleCount), RadicalInverse(i), alpha);

			const core::Vec3 light = h * (2.0f * Dot(view, h)) - view;
			const f32 normalDotLight = Saturate(light.z);
			const f32 normalDotHalf = Saturate(h.z);
			const f32 viewDotHalf = Saturate(Dot(view, h));

			if (normalDotLight > 0.0f)
			{
				const f32 geometryLight = normalDotLight / (normalDotLight * (1.0f - k) + k);
				const f32 geometryView = normalDotView / (normalDotView * (1.0f - k) + k);
				const f32 visibility =
					geometryLight * geometryView * viewDotHalf / std::fmax(normalDotHalf * normalDotView, 1e-5f);

				const f32 fresnel = std::pow(1.0f - viewDotHalf, 5.0f);
				sumScale += (1.0f - fresnel) * visibility;
				sumBias += fresnel * visibility;
			}
		}

		scale = sumScale / static_cast<f32>(sampleCount);
		bias = sumBias / static_cast<f32>(sampleCount);
	}

	constexpr u32 RED_GREEN_MANTISSA_BITS = 6;
	constexpr u32 BLUE_MANTISSA_BITS = 5;
	constexpr u32 GREEN_SHIFT = 11; // red takes bits 0..10
	constexpr u32 BLUE_SHIFT = 22; // green takes bits 11..21

	// A float as an unsigned small float: 5 exponent bits (the bias of a half) above `mantissaBits` of mantissa.
	u32 PackUnsignedSmallFloat(f32 value, u32 mantissaBits)
	{
		if (!(value > 0.0f)) // zero, negative or NaN
		{
			return 0;
		}
		const u32 largest = (30u << mantissaBits) | ((1u << mantissaBits) - 1u);
		u32 bits;
		std::memcpy(&bits, &value, sizeof bits);
		const i32 exponent = static_cast<i32>(bits >> 23) - 127 + 15;

		if (exponent >= 31) // too large, infinity included
		{
			return largest;
		}
		u32 mantissa = bits & 0x7fffffu;
		u32 shift = 23 - mantissaBits;
		u32 exponentBits = 0;

		if (exponent <= 0) // a subnormal result: shift the implicit one in
		{
			shift += static_cast<u32>(1 - exponent);

			if (shift > 24) // below half of the smallest subnormal
			{
				return 0;
			}
			mantissa |= 0x800000u;
		}
		else
		{
			exponentBits = static_cast<u32>(exponent) << mantissaBits;
		}

		const u32 kept = mantissa >> shift;
		const u32 remainder = mantissa & ((1u << shift) - 1u);
		const u32 halfway = 1u << (shift - 1u);
		const u32 roundUp = (remainder > halfway || (remainder == halfway && (kept & 1u))) ? 1u : 0u;

		// rounding may carry into the exponent, and from the largest exponent into infinity
		return std::min(exponentBits + kept + roundUp, largest);
	}

	// Catmull-Rom weights of the four taps around a lookup at fraction `t` between the middle two.
	void CatmullRomWeights(f32 t, f32 (&weights)[4])
	{
		const f32 t2 = t * t;
		const f32 t3 = t2 * t;
		weights[0] = -0.5f * t3 + t2 - 0.5f * t;
		weights[1] = 1.5f * t3 - 2.5f * t2 + 1.0f;
		weights[2] = -1.5f * t3 + 2.0f * t2 + 0.5f * t;
		weights[3] = 0.5f * t3 - 0.5f * t2;
	}

	// x / (1 + x) of a radiance of about 2000: the brightest a smooth cube keeps
	constexpr f32 SMOOTH_COMPRESSED_LIMIT = 0.9995f;

	// The cubic overshoots next to a sharp edge (a bright blob on dark foliage rings to black); a result outside
	// the range of the four nearest texels is that ringing, and is cut back to it.
	f32 RestoreCompressed(f32 compressed, f32 low, f32 high)
	{
		const f32 clamped = std::fmin(std::fmin(std::fmax(compressed, low), high), SMOOTH_COMPRESSED_LIMIT);

		return clamped / (1.0f - clamped);
	}

	// Widens the range of the four nearest texels (the middle taps of the 4 x 4 lookup) by one compressed tap.
	void WidenCenterRange(i32 tapX, i32 tapY, core::Vec3 compressed, core::Vec3& lowest, core::Vec3& highest)
	{
		const bool isCenterTap = (tapX == 1 || tapX == 2) && (tapY == 1 || tapY == 2);

		if (!isCenterTap)
		{
			return;
		}

		lowest =
		{
			.x = std::fmin(lowest.x, compressed.x),
			.y = std::fmin(lowest.y, compressed.y),
			.z = std::fmin(lowest.z, compressed.z),
		};

		highest =
		{
			.x = std::fmax(highest.x, compressed.x),
			.y = std::fmax(highest.y, compressed.y),
			.z = std::fmax(highest.z, compressed.z),
		};
	}

	// Bicubic (Catmull-Rom) lookup of an equirectangular image at (u, v), wrapping around in longitude.
	core::Vec3 SampleEquirectangularSmooth(const f32* rgb, u32 width, u32 height, f32 u, f32 v)
	{
		const i32 h = static_cast<i32>(height);
		const i32 w = static_cast<i32>(width);
		const f32 sx = u * static_cast<f32>(width) - 0.5f;
		const f32 sy = v * static_cast<f32>(height) - 0.5f;
		const i32 sx0 = static_cast<i32>(std::floor(sx));
		const i32 sy0 = static_cast<i32>(std::floor(sy));
		f32 weightsX[4];
		f32 weightsY[4];
		CatmullRomWeights(sx - static_cast<f32>(sx0), weightsX);
		CatmullRomWeights(sy - static_cast<f32>(sy0), weightsY);
		core::Vec3 smooth = {};
		// of the four nearest texels, in the compressed domain
		core::Vec3 lowest =
		{
			.x = 1.0f,
			.y = 1.0f,
			.z = 1.0f,
		};

		core::Vec3 highest = {};

		for (i32 tapY = 0; tapY < 4; ++tapY)
		{
			const i32 cy = std::min(std::max(sy0 - 1 + tapY, 0), h - 1);

			for (i32 tapX = 0; tapX < 4; ++tapX)
			{
				const i32 cx = ((sx0 - 1 + tapX) % w + w) % w;
				const f32* pixel = rgb + (static_cast<size_t>(cy) * width + static_cast<size_t>(cx)) * 3;
				// Filtered as x / (1 + x): a texel thousands of times brighter than its neighbours (the sun) would make
				// the cubic overshoot below zero next to it, a black ring, and the inverse below restores the range.
				const f32 weight = weightsX[tapX] * weightsY[tapY];
				const core::Vec3 compressed =
				{
					.x = pixel[0] / (1.0f + pixel[0]),
					.y = pixel[1] / (1.0f + pixel[1]),
					.z = pixel[2] / (1.0f + pixel[2]),
				};

				smooth = smooth + compressed * weight;

				WidenCenterRange(tapX, tapY, compressed, lowest, highest);
			}
		}

		return
		{
			.x = RestoreCompressed(smooth.x, lowest.x, highest.x),
			.y = RestoreCompressed(smooth.y, lowest.y, highest.y),
			.z = RestoreCompressed(smooth.z, lowest.z, highest.z),
		};
	}

	// Bilinear lookup of an equirectangular image at (u, v), wrapping around in longitude.
	core::Vec3 SampleEquirectangularBilinear(const f32* rgb, u32 width, u32 height, f32 u, f32 v)
	{
		const i32 w = static_cast<i32>(width);
		const f32 x = u * static_cast<f32>(width) - 0.5f;
		const f32 y = std::fmin(std::fmax(v * static_cast<f32>(height) - 0.5f, 0.0f), static_cast<f32>(height - 1));

		const i32 x0 = static_cast<i32>(std::floor(x));
		const i32 y0 = static_cast<i32>(std::floor(y));
		const i32 y1 = std::min(y0 + 1, static_cast<i32>(height) - 1);
		const f32 fx = x - static_cast<f32>(x0);
		const f32 fy = y - static_cast<f32>(y0);
		core::Vec3 value = {};

		for (u32 corner = 0; corner < 4; ++corner)
		{
			const i32 cx = ((x0 + static_cast<i32>(corner & 1u)) % w + w) % w;
			const i32 cy = (corner & 2u) ? y1 : y0;
			const f32 weight = ((corner & 1u) ? fx : 1.0f - fx) * ((corner & 2u) ? fy : 1.0f - fy);

			const f32* pixel = rgb + (static_cast<size_t>(cy) * width + static_cast<size_t>(cx)) * 3;
			value = value +
				core::Vec3
				{
					.x = pixel[0],
					.y = pixel[1],
					.z = pixel[2],
				} * weight;
		}

		return value;
	}

	// Adds radiance x basis x weight of one texel to the running sum of every SH coefficient.
	void AddBasisTerms(
		core::simd::Float4 radiance,
		const f32 (&basis)[render::SH_COEFFICIENT_COUNT],
		core::simd::Float4 weight,
		core::simd::Float4 (&sums)[render::SH_COEFFICIENT_COUNT]
	)
	{
		for (u32 i = 0; i < render::SH_COEFFICIENT_COUNT; ++i)
		{
			const core::simd::Float4 term = core::simd::Mul(core::simd::Mul(radiance, core::simd::Splat(basis[i])), weight);

			sums[i] = core::simd::Add(sums[i], term);
		}
	}

	// Adds the partial sums of one face to the totals (r, g, b of every coefficient).
	void AddFacePartials(
		const f32 (&partials)[render::SH_COEFFICIENT_COUNT][4],
		f32 (&projected)[render::SH_COEFFICIENT_COUNT][3]
	)
	{
		for (u32 i = 0; i < render::SH_COEFFICIENT_COUNT; ++i)
		{
			for (u32 c = 0; c < 3; ++c)
			{
				projected[i][c] += partials[i][c];
			}
		}
	}

	// One cube face of a sky, texel by texel.
	void RenderSkyFace(const render::SkyDesc& sky, u32 size, u32 face, render::EnvironmentCube& cube)
	{
		for (u32 row = 0; row < size; ++row)
		{
			for (u32 column = 0; column < size; ++column)
			{
				StoreTexel
				(
					cube.m_Rgba,
					(static_cast<u64>(face) * size + row) * size + column,
					render::EvaluateSky(sky, render::CubeDirection(face, column, row, size))
				);
			}
		}
	}

	// The image at `averagedWidth` x `averagedHeight`, both no larger than before: each pixel is the mean of the pixels it
	// covers, and every source pixel counts once.
	std::vector<f32> AverageImage(const f32* rgb, u32 width, u32 height, u32 averagedWidth, u32 averagedHeight)
	{
		std::vector<f32> averaged(static_cast<size_t>(averagedWidth) * averagedHeight * 3, 0.0f);

		for (u32 y = 0; y < height; ++y)
		{
			const u64 averagedY = static_cast<u64>(y) * averagedHeight / height;
			const f32* row = rgb + static_cast<size_t>(y) * width * 3;

			for (u32 x = 0; x < width; ++x)
			{
				const u64 averagedX = static_cast<u64>(x) * averagedWidth / width;
				f32* sum = averaged.data() + (averagedY * averagedWidth + averagedX) * 3;
				sum[0] += row[x * 3];
				sum[1] += row[x * 3 + 1];
				sum[2] += row[x * 3 + 2];
			}
		}

		const auto firstOf = [](u32 pixel, u32 size, u32 averagedSize)
		{
			return (static_cast<u64>(pixel) * size + averagedSize - 1) / averagedSize;
		};

		for (u32 y = 0; y < averagedHeight; ++y)
		{
			const u64 rowCount = firstOf(y + 1, height, averagedHeight) - firstOf(y, height, averagedHeight);

			for (u32 x = 0; x < averagedWidth; ++x)
			{
				const u64 columnCount = firstOf(x + 1, width, averagedWidth) - firstOf(x, width, averagedWidth);
				const f32 weight = 1.0f / static_cast<f32>(rowCount * columnCount);
				f32* pixel = averaged.data() + (static_cast<size_t>(y) * averagedWidth + x) * 3;
				pixel[0] *= weight;
				pixel[1] *= weight;
				pixel[2] *= weight;
			}
		}

		return averaged;
	}

	// One cube face of an equirectangular image, turned by the yaw (as its cosine and sine).
	void ConvertEquirectangularFace(
		const f32* rgb,
		u32 width,
		u32 height,
		f32 cosYaw,
		f32 sinYaw,
		u32 face,
		bool isSmooth,
		render::EnvironmentCube& cube
	)
	{
		const u32 size = cube.m_Size;

		for (u32 row = 0; row < size; ++row)
		{
			for (u32 column = 0; column < size; ++column)
			{
				core::Vec3 d = render::CubeDirection(face, column, row, size);
				d =
				{
					.x = cosYaw * d.x + sinYaw * d.z,
					.y = d.y,
					.z = -sinYaw * d.x + cosYaw * d.z,
				};

				const f32 u = std::atan2(d.x, -d.z) / TWO_PI + 0.5f;
				const f32 v = 0.5f - std::asin(std::fmin(std::fmax(d.y, -1.0f), 1.0f)) / core::PI;
				const core::Vec3 value = isSmooth
					? SampleEquirectangularSmooth(rgb, width, height, u, v)
												  : SampleEquirectangularBilinear(rgb, width, height, u, v);

				StoreTexel(cube.m_Rgba, (static_cast<u64>(face) * size + row) * size + column, value);
			}
		}
	}

	// The first path of the studio environments that is a file inside `directory`; false when it holds none.
	bool FindStudioEnvironmentIn(const std::filesystem::path& directory, std::error_code& error, std::string& path)
	{
		for (const std::string_view relativePath : render::STUDIO_ENVIRONMENT_PATHS)
		{
			const std::filesystem::path candidate = directory / relativePath;

			if (std::filesystem::is_regular_file(candidate, error))
			{
				const std::u8string text = candidate.generic_u8string();
				path.assign(reinterpret_cast<const char*>(text.data()), text.size());

				return true;
			}
		}

		return false;
	}

	// Projects one cube face of the source onto the SH basis: radiance x basis x texel solid angle, summed over the face
	// into `partials` (r, g, b and an unused lane per coefficient).
	void ProjectFaceOntoSh(const render::EnvironmentCube& source, u32 face, f32 (&partials)[render::SH_COEFFICIENT_COUNT][4])
	{
		core::simd::Float4 sums[render::SH_COEFFICIENT_COUNT];

		for (core::simd::Float4& sum : sums)
		{
			sum = core::simd::Zero();
		}

		for (u32 row = 0; row < source.m_Size; ++row)
		{
			for (u32 column = 0; column < source.m_Size; ++column)
			{
				const core::Vec3 direction = render::CubeDirection(face, column, row, source.m_Size);

				const u64 index = (static_cast<u64>(face) * source.m_Size + row) * source.m_Size + column;
				const core::simd::Float4 radiance = LoadTexel(source.m_Rgba.data(), index);
				const core::simd::Float4 weight = core::simd::Splat(TexelSolidAngle(column, row, source.m_Size));

				f32 basis[render::SH_COEFFICIENT_COUNT];
				render::EvaluateShBasis(direction, basis);

				AddBasisTerms(radiance, basis, weight, sums);
			}
		}

		for (u32 i = 0; i < render::SH_COEFFICIENT_COUNT; ++i)
		{
			core::simd::Store(partials[i], sums[i]);
		}
	}
} // namespace

namespace render
{
	core::Vec3 EvaluateSky(const SkyDesc& sky, core::Vec3 direction)
	{
		const f32 up = direction.y;
		const core::Vec3 horizon = Vec3Of(sky.m_Horizon);
		const core::Vec3 color = up >= 0.0f
			? Mix(horizon, Vec3Of(sky.m_Zenith), std::pow(Saturate(up), 0.5f))
											: Mix(horizon, Vec3Of(sky.m_Ground), SmoothStep(0.0f, 0.3f, -up));

		const f32 angle = std::acos(std::fmin(std::fmax(Dot(direction, Normalize(Vec3Of(sky.m_SunDirection))), -1.0f), 1.0f));

		const f32 sun = 1.0f - SmoothStep(sky.m_SunAngularRadius, 2.0f * sky.m_SunAngularRadius, angle);

		return color + Vec3Of(sky.m_SunRadiance) * sun;
	}

	core::Vec3 CubeDirection(u32 face, u32 column, u32 row, u32 size)
	{
		const f32 u = 2.0f * (static_cast<f32>(column) + 0.5f) / static_cast<f32>(size) - 1.0f;
		const f32 v = 2.0f * (static_cast<f32>(row) + 0.5f) / static_cast<f32>(size) - 1.0f;
		core::Vec3 d = {};

		switch (face)
		{
			case 0:
				d =
				{
					.x = 1.0f,
					.y = -v,
					.z = -u,
				};

				break;
			case 1:
				d =
				{
					.x = -1.0f,
					.y = -v,
					.z = u,
				};

				break;
			case 2:
				d =
				{
					.x = u,
					.y = 1.0f,
					.z = v,
				};

				break;
			case 3:
				d =
				{
					.x = u,
					.y = -1.0f,
					.z = -v,
				};

				break;
			case 4:
				d =
				{
					.x = u,
					.y = -v,
					.z = 1.0f,
				};

				break;
			default:
				d =
				{
					.x = -u,
					.y = -v,
					.z = -1.0f,
				};

				break;
		}

		return Normalize(d);
	}

	core::Vec3 SampleCube(const render::EnvironmentCube& cube, core::Vec3 direction)
	{
		u32 face = 0;
		u32 column = 0;
		u32 row = 0;
		CubeTexelFromDirection(direction, cube.m_Size, face, column, row);

		return ReadTexel(cube.m_Rgba, (static_cast<u64>(face) * cube.m_Size + row) * cube.m_Size + column);
	}

	void RenderSkyToCube(const SkyDesc& sky, u32 size, render::EnvironmentCube& cube)
	{
		cube.m_Size = size;
		cube.m_Rgba.assign(static_cast<size_t>(render::CUBE_FACE_COUNT) * size * size * 4, 1.0f);

		for (u32 face = 0; face < render::CUBE_FACE_COUNT; ++face)
		{
			RenderSkyFace(sky, size, face, cube);
		}
	}

	void ConvertEquirectangularToCube(
		const f32* rgb,
		u32 width,
		u32 height,
		f32 yawRadians,
		u32 size,
		render::EnvironmentCube& cube,
		bool isSmooth
	)
	{
		cube.m_Size = size;
		cube.m_Rgba.assign(static_cast<size_t>(render::CUBE_FACE_COUNT) * size * size * 4, 1.0f);
		const f32 cosYaw = std::cos(-yawRadians);
		const f32 sinYaw = std::sin(-yawRadians);
		std::vector<f32> averaged;

		if (width > static_cast<u64>(MAXIMUM_SOURCE_WIDTH_FACTOR) * size)
		{
			const u32 averagedWidth = AVERAGED_WIDTH_FACTOR * size;
			const u32 averagedHeight =
				std::clamp(static_cast<u32>(static_cast<u64>(height) * averagedWidth / width), 1u, height);

			averaged = AverageImage(rgb, width, height, averagedWidth, averagedHeight);
			rgb = averaged.data();
			width = averagedWidth;
			height = averagedHeight;
		}

		for (u32 face = 0; face < render::CUBE_FACE_COUNT; ++face)
		{
			ConvertEquirectangularFace(rgb, width, height, cosYaw, sinYaw, face, isSmooth, cube);
		}
	}

	bool FindStudioEnvironment(std::string& path, const char* startDirectory)
	{
		std::error_code error;
		std::filesystem::path directory = startDirectory != nullptr
			? std::filesystem::path(reinterpret_cast<const char8_t*>(startDirectory)) // UTF-8, as SDL gives it
			: std::filesystem::current_path(error);

		directory = std::filesystem::absolute(directory, error);

		while (!directory.empty())
		{
			const bool isFound = FindStudioEnvironmentIn(directory, error, path);

			if (isFound)
			{
				return true;
			}

			const std::filesystem::path parent = directory.parent_path();

			if (parent == directory)
			{
				break;
			}

			directory = parent;
		}

		return false;
	}

	bool LoadEnvironmentCube(
		const char* path,
		f32 yawRadians,
		u32 size,
		render::EnvironmentCube& cube,
		bool isSmooth,
		core::Allocator allocator
	)
	{
		core::Array<u8> bytes(allocator);
		ImageDecodeBuffers pixels;
		u32 width = 0;
		u32 height = 0;

		const platform::PlatformStatus readStatus = platform::ReadWholeFile(path, bytes, MAX_IMAGE_FILE_BYTES);
		bool isDecoded = false;

		if (readStatus == platform::PlatformStatus::OK)
		{
			isDecoded = DecodeHDRImage(bytes.m_Items, bytes.m_Count, width, height, pixels, allocator);

			if (!isDecoded)
			{
				isDecoded = DecodeEXRImage(bytes.m_Items, bytes.m_Count, width, height, pixels, allocator);
			}
		}

		if (!isDecoded)
		{
			const unsigned long long pixelLimit = MAX_DECODED_IMAGE_PIXELS;
			CORE_LOG_ERROR("render: cannot read the environment %s (.hdr or .exr, at most %llu pixels)", path, pixelLimit);

			return false;
		}

		ConvertEquirectangularToCube(pixels.m_Rgb.data(), width, height, yawRadians, size, cube, isSmooth);
		DestroyImageDecodeBuffers(allocator, pixels);

		return true;
	}

	IBLDesc MakeShowcaseIBLDesc()
	{
		return
		{
			.m_SpecularSize = 256,
			.m_SpecularMipCount = 9,
			.m_SpecularSampleCount = 128,
			.m_LutSize = 64,
			.m_BrdfLutSampleCount = 128,
		};
	}

	void EvaluateShBasis(core::Vec3 direction, f32 (&basis)[render::SH_COEFFICIENT_COUNT])
	{
		basis[0] = 0.282095f;
		basis[1] = 0.488603f * direction.y;
		basis[2] = 0.488603f * direction.z;
		basis[3] = 0.488603f * direction.x;
		basis[4] = 1.092548f * direction.x * direction.y;
		basis[5] = 1.092548f * direction.y * direction.z;
		basis[6] = 0.315392f * (3.0f * direction.z * direction.z - 1.0f);
		basis[7] = 1.092548f * direction.x * direction.z;
		basis[8] = 0.546274f * (direction.x * direction.x - direction.y * direction.y);
	}

	u32 PackRg11B10(f32 red, f32 green, f32 blue)
	{
		const u32 packedRed = PackUnsignedSmallFloat(red, RED_GREEN_MANTISSA_BITS);
		const u32 packedGreen = PackUnsignedSmallFloat(green, RED_GREEN_MANTISSA_BITS);
		const u32 packedBlue = PackUnsignedSmallFloat(blue, BLUE_MANTISSA_BITS);

		return packedRed | (packedGreen << GREEN_SHIFT) | (packedBlue << BLUE_SHIFT);
	}

	u32 SpecularMipSize(const BakedIBL& ibl, u32 mip)
	{
		return std::max(1u, ibl.m_SpecularSize >> mip);
	}

	u64 SpecularMipOffset(const BakedIBL& ibl, u32 mip)
	{
		u64 offset = 0;

		for (u32 i = 0; i < mip; ++i)
		{
			const u64 size = SpecularMipSize(ibl, i);
			offset += static_cast<u64>(render::CUBE_FACE_COUNT) * size * size * 4;
		}

		return offset;
	}

	bool IsValidBakedIBL(const BakedIBL& ibl)
	{
		if (ibl.m_SpecularSize == 0 || ibl.m_SpecularMipCount == 0 || ibl.m_LutSize == 0)
		{
			return false;
		}

		// more levels than the size has would shift by its whole width (undefined) and walk a long loop
		const u32 mostMips = static_cast<u32>(std::bit_width(ibl.m_SpecularSize));

		if (ibl.m_SpecularMipCount > mostMips)
		{
			return false;
		}

		const bool isSpecularSized = ibl.m_PrefilteredSpecular.size() == SpecularMipOffset(ibl, ibl.m_SpecularMipCount);
		const u64 lutFloats = static_cast<u64>(ibl.m_LutSize) * ibl.m_LutSize * 2;

		const bool isLutSized = ibl.m_BrdfLut.size() == lutFloats;

		return isSpecularSized && isLutSized;
	}

	// Diffuse: the 9 SH coefficients of the cosine-convolved irradiance of the source.
	static void ProjectShIrradiance(const render::EnvironmentCube& source, BakedIBL& out, jobs::JobSystem* jobSystem)
	{
		// Project the radiance onto the 9 SH basis functions (weighted by solid angle), then fold in the cosine lobe
		// (A0 = pi, A1 = 2 pi / 3, A2 = pi / 4) and the Lambert 1 / pi, so the shader only evaluates sum(c_i * basis_i(n)).
		// One partial sum per face (a job each), added in face order afterwards: the same result for any thread count.
		// r, g, b and an unused lane
		f32 facePartials[render::CUBE_FACE_COUNT][render::SH_COEFFICIENT_COUNT][4] = {};

		const auto projectFaces = [&](u32 begin, u32 end, u32 chunk)
		{
			MARK_UNUSED(chunk);

			for (u32 face = begin; face < end; ++face)
			{
				ProjectFaceOntoSh(source, face, facePartials[face]);
			}
		};

		jobs::ParallelFor(jobSystem, "IBLProjectSh", render::CUBE_FACE_COUNT, 1, projectFaces);
		f32 projected[render::SH_COEFFICIENT_COUNT][3] = {};

		for (u32 face = 0; face < render::CUBE_FACE_COUNT; ++face)
		{
			AddFacePartials(facePartials[face], projected);
		}

		const f32 lobe[render::SH_COEFFICIENT_COUNT] =
		{
			core::PI,
			2.0f * core::PI / 3.0f,
			2.0f * core::PI / 3.0f,
			2.0f * core::PI / 3.0f,
			core::PI / 4.0f,
			core::PI / 4.0f,
			core::PI / 4.0f,
			core::PI / 4.0f,
			core::PI / 4.0f,
		};

		for (u32 i = 0; i < render::SH_COEFFICIENT_COUNT; ++i)
		{
			for (u32 c = 0; c < 3; ++c)
			{
				out.m_ShIrradiance[i][c] = projected[i][c] * lobe[i] / core::PI;
			}
		}
	}

	// The BRDF table (scale and bias per texel), integrated one row per job.
	static void BuildBRDFLut(const IBLDesc& desc, BakedIBL& out, jobs::JobSystem* jobSystem)
	{
		// The BRDF table: row = NdotV, column = roughness, texel centres.
		out.m_LutSize = desc.m_LutSize;
		out.m_BrdfLut.assign(static_cast<size_t>(desc.m_LutSize) * desc.m_LutSize * 2, 0.0f);
		const auto integrateRows = [&](u32 begin, u32 end, u32 chunk)
		{
			MARK_UNUSED(chunk);

			for (u32 row = begin; row < end; ++row)
			{
				const f32 normalDotView = std::fmax((static_cast<f32>(row) + 0.5f) / static_cast<f32>(desc.m_LutSize), 1e-3f);

				for (u32 column = 0; column < desc.m_LutSize; ++column)
				{
					const f32 roughness =
						std::fmax((static_cast<f32>(column) + 0.5f) / static_cast<f32>(desc.m_LutSize), 0.02f);

					f32 scale = 0.0f;
					f32 bias = 0.0f;
					IntegrateBRDF(normalDotView, roughness, desc.m_BrdfLutSampleCount, scale, bias);
					out.m_BrdfLut[(static_cast<size_t>(row) * desc.m_LutSize + column) * 2 + 0] = scale;
					out.m_BrdfLut[(static_cast<size_t>(row) * desc.m_LutSize + column) * 2 + 1] = bias;
				}
			}
		};

		jobs::ParallelFor(jobSystem, "IBLBrdfTable", desc.m_LutSize, ROWS_PER_JOB, integrateRows);
	}

	void BuildIBL(const render::EnvironmentCube& source, const IBLDesc& desc, BakedIBL& out, jobs::JobSystem* jobSystem)
	{
		out = BakedIBL{};
		ProjectShIrradiance(source, out, jobSystem);

		// Specular: mip 0 is the mirror (the source resampled), the others are GGX-filtered for rising roughness.
		out.m_SpecularSize = desc.m_SpecularSize;
		out.m_SpecularMipCount = std::max(1u, desc.m_SpecularMipCount);
		out.m_PrefilteredSpecular.assign(SpecularMipOffset(out, out.m_SpecularMipCount), 0.0f);
		SourceMips sourceMips;
		BuildSourceMips(source, sourceMips, jobSystem);

		for (u32 mip = 0; mip < out.m_SpecularMipCount; ++mip)
		{
			const f32 roughness =
				out.m_SpecularMipCount > 1
				? static_cast<f32>(mip) / static_cast<f32>(out.m_SpecularMipCount - 1)
				: 0.0f;
			PrefilterMip
			(
				sourceMips,
				roughness,
				SpecularMipSize(out, mip),
				roughness == 0.0f ? 1u : desc.m_SpecularSampleCount,
				out.m_PrefilteredSpecular.data() + SpecularMipOffset(out, mip),
				jobSystem
			);
		}

		BuildBRDFLut(desc, out, jobSystem);
	}

} // namespace render
