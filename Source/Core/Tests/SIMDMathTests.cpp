// Source/Core/Tests/SIMDMathTests.cpp
// The SIMD paths of Math.h against the scalar reference (core::scalar) on random inputs.
//
// Accuracy contract:
//   - Where the build cannot fuse multiply-adds (x86 without FMA, simd::IS_BITWISE_EXACT) the results are equal.
//   - Elsewhere (NEON, FMA builds) each result is within MAX_ULP_OF_MAGNITUDE * FLT_EPSILON * S.
//     S is the sum of the absolute values of the terms of its dot product.
//     That product is the bound a single changed rounding of the last addition cannot exceed.

#include <cfloat>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Math.h"

namespace
{
	constexpr f32 MAX_ULP_OF_MAGNITUDE = 4.0f;
	// a cull decision may differ only for a sphere this close to a plane
	constexpr f32 CULL_BOUNDARY_TOLERANCE = 1e-3f;
	constexpr u32 ROUNDS = 200;

	struct RandomSource
	{
		u32 m_State = 0x12345678u;

		u32 Next() // xorshift32
		{
			m_State ^= m_State << 13;
			m_State ^= m_State >> 17;
			m_State ^= m_State << 5;

			return m_State;
		}

		f32 Range(f32 low, f32 high)
		{
			return low +
				(high - low) * (static_cast<f32>(Next() >> 8) / static_cast<f32>(1u << 24));
		}
	};

	bool IsClose(f32 simdValue, f32 scalarValue, f32 magnitude)
	{
		if (core::simd::IS_BITWISE_EXACT)
		{
			return simdValue == scalarValue; // equal values; +0 and -0 count as equal
		}

		return std::fabs(simdValue - scalarValue) <= MAX_ULP_OF_MAGNITUDE * FLT_EPSILON * magnitude;
	}

	core::Affine RandomAffine(RandomSource& random)
	{
		core::Affine a;

		for (f32& value : a.m_Values)
		{
			value = random.Range(-4.0f, 4.0f);
		}

		return a;
	}

	core::Mat4 RandomMat4(RandomSource& random)
	{
		core::Mat4 m;

		for (f32& value : m.m_Values)
		{
			value = random.Range(-4.0f, 4.0f);
		}

		return m;
	}

	core::Vec3 RandomVec3(RandomSource& random, f32 extent)
	{
		return
		{
			.x = random.Range(-extent, extent),
			.y = random.Range(-extent, extent),
			.z = random.Range(-extent, extent),
		};
	}

	// Sum of |a * b| of the dot product of one row with a point (x, y, z, 1): the magnitude the error bound scales with.
	f32 RowMagnitude(const f32* row, core::Vec3 p)
	{
		return std::fabs(row[0] * p.x) + std::fabs(row[1] * p.y) + std::fabs(row[2] * p.z) + std::fabs(row[3]);
	}

	const u32 COUNTS[] = { 0, 1, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 100, 1001 };

	core::Frustum MakeTestFrustum()
	{
		const core::Mat4 projection = core::Perspective(core::PI * 0.4f, 1.6f, 0.5f, 60.0f);

		return core::ExtractFrustum(core::Multiply
		(
			projection,
			core::LookAt
			(
				{
					.x = 3,
					.y = 2,
					.z = 30,
				},
				{
					.x = 0,
					.y = 0,
					.z = 0,
				},
				{
					.x = 0,
					.y = 1,
					.z = 0,
				}
			)
		));
	}

	// Smallest |distance + radius| over the planes: how close a sphere is to flipping a cull decision.
	f32 BoundaryMargin(const core::Frustum& frustum, core::Vec3 c, f32 radius)
	{
		f32 margin = 1e30f;

		for (const auto& plane : frustum.m_Planes)
		{
			margin = std::fmin(margin, std::fabs(plane[0] * c.x + plane[1] * c.y + plane[2] * c.z + plane[3] + radius));
		}

		return margin;
	}
} // namespace

TEST_CASE("SimdBackendIsNamed")
{
	MESSAGE
	(
		"SIMD backend: " << core::simd::LevelName(core::simd::ACTIVE_LEVEL)
						 << ", bitwise exact: " << core::simd::IS_BITWISE_EXACT
	);

	CHECK(std::string(core::simd::LevelName(core::simd::ACTIVE_LEVEL)).size() > 0);
}

TEST_CASE("SimdVectorOperationsMatchScalarMath")
{
	const f32 a[4] = { 1.5f, -2.0f, 0.25f, 8.0f };
	const f32 b[4] = { -0.5f, 4.0f, 0.25f, -8.0f };
	f32 out[4];
	core::simd::Store(out, core::simd::Add(core::simd::Load(a), core::simd::Load(b)));
	CHECK((out[0] == 1.0f && out[1] == 2.0f && out[2] == 0.5f && out[3] == 0.0f));
	core::simd::Store(out, core::simd::Mul(core::simd::Load(a), core::simd::Load(b)));
	CHECK((out[0] == -0.75f && out[1] == -8.0f && out[2] == 0.0625f && out[3] == -64.0f));
	core::simd::Store(out, core::simd::Abs(core::simd::Load(b)));
	CHECK((out[0] == 0.5f && out[1] == 4.0f && out[2] == 0.25f && out[3] == 8.0f));
	core::simd::Store(out, core::simd::Abs(core::simd::Splat(-0.0f)));
	CHECK_FALSE(std::signbit(out[0])); // every backend clears the sign of a negative zero
	core::simd::Store(out, core::simd::Sqrt(core::simd::Set(4.0f, 9.0f, 0.0f, 2.25f)));
	CHECK((out[0] == 2.0f && out[1] == 3.0f && out[2] == 0.0f && out[3] == 1.5f));
	// GreaterEqual: lanes 0, 2 and 3 true (1.5 >= -0.5, 0.25 >= 0.25, 8 >= -8); lane 1 false (-2 < 4).
	CHECK(core::simd::MoveMask(core::simd::GreaterEqual(core::simd::Load(a), core::simd::Load(b))) == 13u);
	core::simd::Store
	(
		out,
		core::simd::Select
		(
			core::simd::GreaterEqual(core::simd::Load(a), core::simd::Load(b)),
			core::simd::Splat(1.0f),
			core::simd::Splat(2.0f)
		)
	);

	CHECK((out[0] == 1.0f && out[1] == 2.0f && out[2] == 1.0f && out[3] == 1.0f));
	// Greater: lanes 0 and 3 (1.5 > -0.5, 8 > -8); Less: lane 1 only (-2 < 4). Equal lanes (lane 2) and NaN are false for both.
	CHECK(core::simd::MoveMask(core::simd::Greater(core::simd::Load(a), core::simd::Load(b))) == 9u);
	CHECK(core::simd::MoveMask(core::simd::Less(core::simd::Load(a), core::simd::Load(b))) == 2u);
	const core::simd::Float4 notANumber = core::simd::Splat(std::numeric_limits<f32>::quiet_NaN());
	CHECK(core::simd::MoveMask(core::simd::Greater(notANumber, core::simd::Load(b))) == 0u);
	CHECK(core::simd::MoveMask(core::simd::Less(core::simd::Load(a), notANumber)) == 0u);
	core::simd::Float4 r0 = core::simd::Set(0, 1, 2, 3);
	core::simd::Float4 r1 = core::simd::Set(4, 5, 6, 7);
	core::simd::Float4 r2 = core::simd::Set(8, 9, 10, 11);
	core::simd::Float4 r3 = core::simd::Set(12, 13, 14, 15);
	core::simd::Transpose4x4(r0, r1, r2, r3);
	core::simd::Store(out, r1);
	CHECK((out[0] == 1.0f && out[1] == 5.0f && out[2] == 9.0f && out[3] == 13.0f));
	core::simd::Store(out, r3);
	CHECK((out[0] == 3.0f && out[1] == 7.0f && out[2] == 11.0f && out[3] == 15.0f));
}

TEST_CASE("SimdMat4MultiplyMatchesScalar")
{
	RandomSource random;

	for (u32 round = 0; round < ROUNDS; ++round)
	{
		const core::Mat4 a = RandomMat4(random);
		const core::Mat4 b = RandomMat4(random);
		const core::Mat4 fast = core::Multiply(a, b);
		const core::Mat4 reference = core::scalar::Multiply(a, b);

		for (u32 row = 0; row < 4; ++row)
		{
			for (u32 column = 0; column < 4; ++column)
			{
				f32 magnitude = 0.0f;

				for (u32 k = 0; k < 4; ++k)
				{
					magnitude += std::fabs(a.m_Values[row * 4 + k] * b.m_Values[k * 4 + column]);
				}

				CHECK(IsClose(fast.m_Values[row * 4 + column], reference.m_Values[row * 4 + column], magnitude));
			}
		}
	}
}

TEST_CASE("SimdMat4TimesVec4MatchesScalar")
{
	RandomSource random;

	for (u32 round = 0; round < ROUNDS; ++round)
	{
		const core::Mat4 m = RandomMat4(random);
		const core::Vec4 v =
		{
			.x = random.Range(-9, 9),
			.y = random.Range(-9, 9),
			.z = random.Range(-9, 9),
			.w = random.Range(-9, 9),
		};

		const core::Vec4 fast = core::Multiply(m, v);
		const core::Vec4 reference = core::scalar::Multiply(m, v);
		const f32 inputs[4] = { v.x, v.y, v.z, v.w };
		const f32 fastValues[4] = { fast.x, fast.y, fast.z, fast.w };
		const f32 referenceValues[4] = { reference.x, reference.y, reference.z, reference.w };

		for (u32 row = 0; row < 4; ++row)
		{
			f32 magnitude = 0.0f;

			for (u32 k = 0; k < 4; ++k)
			{
				magnitude += std::fabs(m.m_Values[row * 4 + k] * inputs[k]);
			}

			CHECK(IsClose(fastValues[row], referenceValues[row], magnitude));
		}
	}
}

TEST_CASE("SimdComposeMatchesScalarAndBatchMayRunInPlace")
{
	RandomSource random;

	for (u32 round = 0; round < ROUNDS; ++round)
	{
		const core::Affine outer = RandomAffine(random);
		std::vector<core::Affine> inners(1 + round % 9);

		for (core::Affine& inner : inners)
		{
			inner = RandomAffine(random);
		}

		std::vector<core::Affine> batch = inners;
		// in place
		core::ComposeAffines(outer, batch.data(), static_cast<u32>(batch.size()), batch.data());

		for (size_t i = 0; i < inners.size(); ++i)
		{
			const core::Affine single = core::Compose(outer, inners[i]);
			const core::Affine reference = core::scalar::Compose(outer, inners[i]);

			for (u32 row = 0; row < 3; ++row)
			{
				for (u32 column = 0; column < 4; ++column)
				{
					f32 magnitude = 0.0f;

					for (u32 k = 0; k < 3; ++k)
					{
						magnitude += std::fabs(outer.m_Values[row * 4 + k] * inners[i].m_Values[k * 4 + column]);
					}

					magnitude += std::fabs(column == 3 ? outer.m_Values[row * 4 + 3] : 0.0f);
					const u32 index = row * 4 + column;
					CHECK(IsClose(single.m_Values[index], reference.m_Values[index], magnitude));
					CHECK(IsClose(batch[i].m_Values[index], reference.m_Values[index], magnitude));
				}
			}
		}
	}
}

TEST_CASE("SimdTransformPointsMatchScalar")
{
	RandomSource random;

	for (const u32 count : COUNTS)
	{
		const core::Affine a = RandomAffine(random);
		std::vector<f32> x(count), y(count), z(count);
		std::vector<core::Vec3> points(count);

		for (u32 i = 0; i < count; ++i)
		{
			points[i] = RandomVec3(random, 50.0f);
			x[i] = points[i].x;
			y[i] = points[i].y;
			z[i] = points[i].z;
		}

		std::vector<f32> outX(count), outY(count), outZ(count);
		core::TransformPoints(a, x.data(), y.data(), z.data(), count, outX.data(), outY.data(), outZ.data());

		std::vector<core::Vec3> outPoints(count);
		core::TransformPoints(a, points.data(), count, outPoints.data());
		std::vector<f32> inPlaceX = x, inPlaceY = y, inPlaceZ = z;
		core::TransformPoints
		(
			a,
			inPlaceX.data(),
			inPlaceY.data(),
			inPlaceZ.data(),
			count,
			inPlaceX.data(),
			inPlaceY.data(),
			inPlaceZ.data()
		);

		for (u32 i = 0; i < count; ++i)
		{
			const core::Vec3 reference = core::TransformPoint(a, points[i]);
			const f32 magnitudeX = RowMagnitude(a.m_Values, points[i]);
			const f32 magnitudeY = RowMagnitude(a.m_Values + 4, points[i]);
			const f32 magnitudeZ = RowMagnitude(a.m_Values + 8, points[i]);
			CHECK(IsClose(outX[i], reference.x, magnitudeX));
			CHECK(IsClose(outY[i], reference.y, magnitudeY));
			CHECK(IsClose(outZ[i], reference.z, magnitudeZ));
			CHECK(IsClose(outPoints[i].x, reference.x, magnitudeX));
			CHECK(IsClose(outPoints[i].y, reference.y, magnitudeY));
			CHECK(IsClose(outPoints[i].z, reference.z, magnitudeZ));
			CHECK(inPlaceX[i] == outX[i]);
			CHECK(inPlaceY[i] == outY[i]);
			CHECK(inPlaceZ[i] == outZ[i]);
		}
	}
}

TEST_CASE("TransformSphereCoversAShearedSphere")
{
	// A rotation of 45 degrees about Y under a parent that scales X by 2: the columns are no longer perpendicular and
	// the longest one is 1.58, while the unit sphere reaches 2 along X.
	core::Affine sheared = core::MakeAffine
	(
		{
			.x = 0,
			.y = 0,
			.z = 0,
		},
		core::PI * 0.25f,
		1.0f
	);

	for (u32 column = 0; column < 3; ++column)
	{
		sheared.m_Values[column] *= 2.0f;
	}

	const core::Sphere unit
	{
		.m_Center = {},
		.m_Radius = 1.0f,
	}; // at the origin

	CHECK(core::TransformSphere(unit, sheared).m_Radius == doctest::Approx(2.0f));
	CHECK(core::scalar::TransformSphere(unit, sheared).m_Radius == doctest::Approx(2.0f));
	// Perpendicular axes keep the exact scale.
	CHECK(core::TransformSphere(unit, core::MakeAffine({ 1, 2, 3 }, 0.7f, 3.0f)).m_Radius == doctest::Approx(3.0f));

	// Any transform: no point of the sphere's surface ends up outside the result.
	constexpr f32 ROUNDING_SLACK = 1.0001f;
	RandomSource random;

	for (u32 round = 0; round < ROUNDS; ++round)
	{
		const core::Affine a = RandomAffine(random);
		const core::Sphere bounds = core::TransformSphere(unit, a);

		for (u32 sample = 0; sample < 32; ++sample)
		{
			const core::Vec3 surface = core::Normalize(RandomVec3(random, 1.0f));
			const core::Vec3 moved = core::TransformPoint(a, surface);
			CHECK(core::Length(moved - bounds.m_Center) <= bounds.m_Radius * ROUNDING_SLACK);
		}
	}
}

TEST_CASE("SimdTransformSphereAndBatchMatchScalar")
{
	RandomSource random;

	for (u32 round = 0; round < ROUNDS; ++round)
	{
		const u32 count = 1 + round % 13;
		std::vector<core::Sphere> locals(count);
		std::vector<core::Affine> transforms(count);

		for (u32 i = 0; i < count; ++i)
		{
			locals[i] =
			{
				.m_Center = RandomVec3(random, 20.0f),
				.m_Radius = random.Range(0.1f, 5.0f),
			};

			transforms[i] = RandomAffine(random);
		}

		std::vector<core::Sphere> batch(count);
		core::TransformSpheres(locals.data(), transforms.data(), count, batch.data());

		for (u32 i = 0; i < count; ++i)
		{
			const core::Sphere single = core::TransformSphere(locals[i], transforms[i]);
			const core::Sphere reference = core::scalar::TransformSphere(locals[i], transforms[i]);
			const f32* m = transforms[i].m_Values;
			const f32 scaleMagnitude = std::sqrt(m[0] * m[0] + m[4] * m[4] + m[8] * m[8]) +
				std::sqrt(m[1] * m[1] + m[5] * m[5] + m[9] * m[9]) +
				std::sqrt(m[2] * m[2] + m[6] * m[6] + m[10] * m[10]);

			const f32 radiusMagnitude = locals[i].m_Radius * scaleMagnitude;
			const core::Sphere candidates[2] = { single, batch[i] };

			for (const core::Sphere& candidate : candidates)
			{
				CHECK(IsClose(candidate.m_Center.x, reference.m_Center.x, RowMagnitude(m, locals[i].m_Center)));

				CHECK(IsClose(candidate.m_Center.y, reference.m_Center.y, RowMagnitude(m + 4, locals[i].m_Center)));

				CHECK(IsClose(candidate.m_Center.z, reference.m_Center.z, RowMagnitude(m + 8, locals[i].m_Center)));

				// The radius scale goes through a square root: allow its bound twice.
				CHECK(IsClose(candidate.m_Radius, reference.m_Radius, 2.0f * radiusMagnitude));
			}
		}
	}
}

TEST_CASE("SimdTransformAabbMatchesScalarAndEnclosesTheCorners")
{
	RandomSource random;

	for (u32 round = 0; round < ROUNDS; ++round)
	{
		const core::Affine a = RandomAffine(random);
		const core::Vec3 corner = RandomVec3(random, 10.0f);
		const core::Vec3 other = RandomVec3(random, 10.0f);
		const core::Aabb box =
		{
			.m_Min =
			{
				.x = std::fmin(corner.x, other.x),
				.y = std::fmin(corner.y, other.y),
				.z = std::fmin(corner.z, other.z),
			},
			.m_Max =
			{
				.x = std::fmax(corner.x, other.x),
				.y = std::fmax(corner.y, other.y),
				.z = std::fmax(corner.z, other.z),
			},
		};

		const core::Aabb fast = core::TransformAabb(a, box);
		const core::Aabb reference = core::scalar::TransformAabb(a, box);
		// |matrix| <= 4, |coordinates| <= 10 plus the extent: a generous bound
		const f32 magnitude = 4.0f * 4.0f * 30.0f;
		CHECK(IsClose(fast.m_Min.x, reference.m_Min.x, magnitude));
		CHECK(IsClose(fast.m_Min.y, reference.m_Min.y, magnitude));
		CHECK(IsClose(fast.m_Min.z, reference.m_Min.z, magnitude));
		CHECK(IsClose(fast.m_Max.x, reference.m_Max.x, magnitude));
		CHECK(IsClose(fast.m_Max.y, reference.m_Max.y, magnitude));
		CHECK(IsClose(fast.m_Max.z, reference.m_Max.z, magnitude));

		// Property: every transformed corner lies inside the result (up to rounding).
		for (u32 corners = 0; corners < 8; ++corners)
		{
			const core::Vec3 p = core::TransformPoint
			(
				a,
				{
					.x = (corners & 1u) ? box.m_Max.x : box.m_Min.x,
					.y = (corners & 2u) ? box.m_Max.y : box.m_Min.y,
					.z = (corners & 4u) ? box.m_Max.z : box.m_Min.z,
				}
			);

			CHECK(p.x >= fast.m_Min.x - 1e-3f);
			CHECK(p.x <= fast.m_Max.x + 1e-3f);
			CHECK(p.y >= fast.m_Min.y - 1e-3f);
			CHECK(p.y <= fast.m_Max.y + 1e-3f);
			CHECK(p.z >= fast.m_Min.z - 1e-3f);
			CHECK(p.z <= fast.m_Max.z + 1e-3f);
		}
	}
}

TEST_CASE("SimdCullSpheresMatchesScalar")
{
	RandomSource random;
	const core::Frustum frustum = MakeTestFrustum();
	constexpr u32 PASS_BIT = 2;

	for (const u32 count : COUNTS)
	{
		std::vector<f32> x(count), y(count), z(count), radius(count);
		std::vector<u32> passMask(count);

		for (u32 i = 0; i < count; ++i)
		{
			const core::Vec3 c = RandomVec3(random, 60.0f);
			x[i] = c.x;
			y[i] = c.y;
			z[i] = c.z;
			radius[i] = random.Range(0.0f, 4.0f);
			passMask[i] = random.Next() & 3u;
		}

		for (const bool useMask : { false, true })
		{
			const u32* mask = useMask ? passMask.data() : nullptr;
			std::vector<u32> fastRows(count + 1), referenceRows(count + 1);
			const u32 fastCount =
				core::CullSpheres(frustum, x.data(), y.data(), z.data(), radius.data(), mask, PASS_BIT, count, fastRows.data());

			const u32 referenceCount = core::scalar::CullSpheres
			(
				frustum,
				x.data(),
				y.data(),
				z.data(),
				radius.data(),
				mask,
				PASS_BIT,
				count,
				referenceRows.data()
			);

			CHECK(fastCount <= count);
			// Rows must be ascending; a row may differ from the reference only when it sits on a plane (FMA builds).
			std::vector<bool> inFast(count, false), inReference(count, false);

			for (u32 i = 0; i < fastCount; ++i)
			{
				inFast[fastRows[i]] = true;
				CHECK((i == 0 || fastRows[i] > fastRows[i - 1]));
			}

			for (u32 i = 0; i < referenceCount; ++i)
			{
				inReference[referenceRows[i]] = true;
			}

			for (u32 i = 0; i < count; ++i)
			{
				if (inFast[i] != inReference[i])
				{
					CHECK_FALSE(core::simd::IS_BITWISE_EXACT);
					CHECK(BoundaryMargin(frustum, { x[i], y[i], z[i] }, radius[i]) < CULL_BOUNDARY_TOLERANCE);
				}

				if (mask != nullptr && inFast[i])
				{
					CHECK((passMask[i] & PASS_BIT) != 0);
				}
			}

			if (core::simd::IS_BITWISE_EXACT)
			{
				CHECK(fastCount == referenceCount);
			}
		}
	}
}

TEST_CASE("SimdCullSpheresAgreesWithIsSphereInFrustumAwayFromPlanes")
{
	RandomSource random;
	const core::Frustum frustum = MakeTestFrustum();
	constexpr u32 COUNT = 500;
	std::vector<f32> x(COUNT), y(COUNT), z(COUNT), radius(COUNT);

	for (u32 i = 0; i < COUNT; ++i)
	{
		const core::Vec3 c = RandomVec3(random, 60.0f);
		x[i] = c.x;
		y[i] = c.y;
		z[i] = c.z;
		radius[i] = random.Range(0.0f, 4.0f);
	}

	std::vector<u32> rows(COUNT);
	const u32 visible = core::CullSpheres(frustum, x.data(), y.data(), z.data(), radius.data(), nullptr, 0, COUNT, rows.data());

	u32 cursor = 0;

	for (u32 i = 0; i < COUNT; ++i)
	{
		const bool expected = core::IsSphereInFrustum
		(
			frustum,
			{
				.m_Center =
				{
					.x = x[i],
					.y = y[i],
					.z = z[i],
				},
				.m_Radius = radius[i],
			}
		);

		const bool actual = cursor < visible && rows[cursor] == i;
		cursor += actual ? 1u : 0u;

		if (BoundaryMargin
		(
			frustum,
			{
				.x = x[i],
				.y = y[i],
				.z = z[i],
			},
			radius[i]
		) > CULL_BOUNDARY_TOLERANCE)
		{
			CHECK(actual == expected);
		}
	}

	CHECK(cursor == visible);
	CHECK(visible > 0);
	CHECK(visible < COUNT);
}

TEST_CASE("SimdTransformVec4sMatchesScalarAndMayRunInPlace")
{
	RandomSource random;

	for (const u32 count : COUNTS)
	{
		const core::Mat4 m = RandomMat4(random);
		std::vector<core::Vec4> in(count);

		for (core::Vec4& v : in)
		{
			v =
			{
				.x = random.Range(-9, 9),
				.y = random.Range(-9, 9),
				.z = random.Range(-9, 9),
				.w = random.Range(-9, 9),
			};
		}

		std::vector<core::Vec4> out(count), reference(count), inPlace = in;
		core::TransformVec4s(m, in.data(), count, out.data());
		core::scalar::TransformVec4s(m, in.data(), count, reference.data());
		core::TransformVec4s(m, inPlace.data(), count, inPlace.data());

		for (u32 i = 0; i < count; ++i)
		{
			const f32 inputs[4] = { in[i].x, in[i].y, in[i].z, in[i].w };
			const f32 fast[4] = { out[i].x, out[i].y, out[i].z, out[i].w };
			const f32 expected[4] = { reference[i].x, reference[i].y, reference[i].z, reference[i].w };

			const f32 viaMultiply[4] =
			{
				core::Multiply(m, in[i]).x,
				core::Multiply(m, in[i]).y,
				core::Multiply(m, in[i]).z,
				core::Multiply(m, in[i]).w,
			};

			const f32 inPlaceValues[4] = { inPlace[i].x, inPlace[i].y, inPlace[i].z, inPlace[i].w };

			for (u32 row = 0; row < 4; ++row)
			{
				f32 magnitude = 0.0f;

				for (u32 k = 0; k < 4; ++k)
				{
					magnitude += std::fabs(m.m_Values[row * 4 + k] * inputs[k]);
				}

				CHECK(IsClose(fast[row], expected[row], magnitude));
				CHECK(IsClose(viaMultiply[row], expected[row], magnitude));
				CHECK(inPlaceValues[row] == fast[row]);
			}
		}
	}
}
