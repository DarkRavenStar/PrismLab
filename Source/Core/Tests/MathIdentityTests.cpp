// Source/Core/Tests/MathIdentityTests.cpp
// Mathematical identities of Math.h on random inputs, independent of any other implementation.
//
// Identities:
//   - A matrix times its inverse is the identity.
//   - Rotations keep lengths and angles.
//   - quaternion -> matrix -> quaternion returns the rotation.
//   - The transpose of a rotation is its inverse.
//   - A projection maps the near plane to depth 0 and the far plane to depth 1.
//   - The frustum planes contain the frustum's corner points.
//
// Tolerances are absolute and chosen for 32-bit floats with values of order 1 to 100.

#include <cmath>
#include <limits>

#include "doctest/doctest.h"

#include "Core/Math.h"

namespace
{
	constexpr u32 ROUNDS = 300;
	// M * Inverse(M) entries: conditioning of the random matrices below keeps this safe
	constexpr f32 IDENTITY_TOLERANCE = 2e-4f;
	// relative: the elements of a rotation matrix made from a unit quaternion are off by a few ULP
	constexpr f32 ROTATION_TOLERANCE = 2e-5f;
	// frustum corners are up to ~50 units away and come from a float inverse
	constexpr f32 CORNER_TOLERANCE = 5e-3f;

	struct RandomSource
	{
		u32 m_State = 0x9e3779b1u;

		u32 Next()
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

	core::Vec3 RandomUnitVector(RandomSource& random)
	{
		for (;;)
		{
			const core::Vec3 v =
			{
				.x = random.Range(-1, 1),
				.y = random.Range(-1, 1),
				.z = random.Range(-1, 1),
			};

			const f32 length = core::Length(v);

			if (length > 0.1f && length <= 1.0f)
			{
				return v * (1.0f / length);
			}
		}
	}

	core::Mat4 RandomRotation(RandomSource& random, f32 maxAngle)
	{
		return core::QuatToMat4(core::QuatFromAxisAngle(RandomUnitVector(random), random.Range(0.0f, maxAngle)));
	}

	// A random matrix that is safely invertible: a rotation, a scale between 0.5 and 3 per axis, and a translation.
	core::Mat4 RandomInvertible(RandomSource& random)
	{
		core::Mat4 scale;
		scale.m_Values[0] = random.Range(0.5f, 3.0f);
		scale.m_Values[5] = random.Range(0.5f, 3.0f);
		scale.m_Values[10] = random.Range(0.5f, 3.0f);
		core::Mat4 translation;
		translation.m_Values[3] = random.Range(-20.0f, 20.0f);
		translation.m_Values[7] = random.Range(-20.0f, 20.0f);
		translation.m_Values[11] = random.Range(-20.0f, 20.0f);

		return core::Multiply(translation, core::Multiply(RandomRotation(random, core::PI), scale));
	}

	core::Vec3 RotateDirection(const core::Mat4& m, core::Vec3 v)
	{
		const core::Vec4 result = core::Multiply
		(
			m,
			core::Vec4
			{
				.x = v.x,
				.y = v.y,
				.z = v.z,
				.w = 0.0f,
			}
		);

		return
		{
			.x = result.x,
			.y = result.y,
			.z = result.z,
		};
	}

	void CheckIsIdentity(const core::Mat4& m, f32 tolerance)
	{
		for (u32 row = 0; row < 4; ++row)
		{
			for (u32 column = 0; column < 4; ++column)
			{
				CHECK(std::fabs(m.m_Values[row * 4 + column] - (row == column ? 1.0f : 0.0f)) <= tolerance);
			}
		}
	}
} // namespace

TEST_CASE("InverseTimesMatrixIsIdentity")
{
	RandomSource random;

	for (u32 round = 0; round < ROUNDS; ++round)
	{
		const core::Mat4 m = RandomInvertible(random);
		core::Mat4 inverse;
		REQUIRE(core::Inverse(m, inverse));
		CheckIsIdentity(core::Multiply(m, inverse), IDENTITY_TOLERANCE);
		CheckIsIdentity(core::Multiply(inverse, m), IDENTITY_TOLERANCE);
	}
}

TEST_CASE("InverseOfProjectionTimesProjectionIsIdentity")
{
	RandomSource random;

	for (u32 round = 0; round < ROUNDS; ++round)
	{
		const core::Mat4 projection = core::Perspective
		(
			random.Range(0.4f, 2.0f),
			random.Range(0.5f, 2.5f),
			random.Range(0.1f, 1.0f),
			random.Range(20.0f, 200.0f)
		);

		core::Mat4 inverse;
		REQUIRE(core::Inverse(projection, inverse));
		CheckIsIdentity(core::Multiply(projection, inverse), IDENTITY_TOLERANCE);
	}
}

TEST_CASE("InverseReportsSingularMatrices")
{
	core::Mat4 zeroRow;
	zeroRow.m_Values[5] = 0.0f; // the second row becomes zero
	core::Mat4 untouched;
	untouched.m_Values[0] = 7.0f;
	core::Mat4 out = untouched;
	CHECK_FALSE(core::Inverse(zeroRow, out));
	CHECK(out.m_Values[0] == 7.0f); // out is left as it was
	core::Mat4 duplicated;

	for (u32 column = 0; column < 4; ++column)
	{
		duplicated.m_Values[4 + column] = duplicated.m_Values[column]; // row 1 = row 0
	}

	CHECK_FALSE(core::Inverse(duplicated, out));
	core::Mat4 notANumber;
	notANumber.m_Values[10] = std::nanf("");
	CHECK_FALSE(core::Inverse(notANumber, out));
	// An infinite element, on the diagonal or beside it, with a matrix that is otherwise the identity.
	const u32 elements[] = { 0, 3, 12 };

	for (u32 element : elements)
	{
		core::Mat4 infinite;
		infinite.m_Values[element] = std::numeric_limits<f32>::infinity();
		CHECK_FALSE(core::Inverse(infinite, out));
	}

	CHECK(out.m_Values[0] == 7.0f);
}

TEST_CASE("RotationsKeepLengthsAndAngles")
{
	RandomSource random;

	for (u32 round = 0; round < ROUNDS; ++round)
	{
		const core::Mat4 rotation = RandomRotation(random, core::PI);
		const core::Vec3 a =
		{
			.x = random.Range(-9, 9),
			.y = random.Range(-9, 9),
			.z = random.Range(-9, 9),
		};

		const core::Vec3 b =
		{
			.x = random.Range(-9, 9),
			.y = random.Range(-9, 9),
			.z = random.Range(-9, 9),
		};

		const core::Vec3 ra = RotateDirection(rotation, a);
		const core::Vec3 rb = RotateDirection(rotation, b);
		const f32 scale = core::Length(a) * core::Length(b);
		CHECK(std::fabs(core::Length(ra) - core::Length(a)) <= ROTATION_TOLERANCE * core::Length(a));
		// equal dot products = equal angles
		CHECK(std::fabs(core::Dot(ra, rb) - core::Dot(a, b)) <= ROTATION_TOLERANCE * scale);

		const core::Vec3 crossBefore = core::Cross(a, b);
		const core::Vec3 crossAfter = core::Cross(ra, rb);
		// handedness is preserved (determinant +1)
		const core::Vec3 rotatedCross = RotateDirection(rotation, crossBefore);

		CHECK(core::Length(crossAfter - rotatedCross) <= ROTATION_TOLERANCE * scale * 4.0f);
	}
}

TEST_CASE("RotationAboutAxisFixesTheAxisAndTurnsRightHanded")
{
	const core::Mat4 quarterTurnAboutZ = core::QuatToMat4(core::QuatFromAxisAngle
	(
		{
			.x = 0,
			.y = 0,
			.z = 1,
		},
		core::PI * 0.5f
	));

	const core::Vec3 x = RotateDirection
	(
		quarterTurnAboutZ,
		{
			.x = 1,
			.y = 0,
			.z = 0,
		}
	);

	CHECK(std::fabs(x.x) <= 1e-6f);
	CHECK(std::fabs(x.y - 1.0f) <= 1e-6f); // x turns towards y: counter-clockwise seen from +z
	const core::Vec3 z = RotateDirection
	(
		quarterTurnAboutZ,
		{
			.x = 0,
			.y = 0,
			.z = 1,
		}
	);

	CHECK(std::fabs(z.z - 1.0f) <= 1e-6f);
}

TEST_CASE("QuaternionMatrixQuaternionRoundTrip")
{
	RandomSource random;

	for (u32 round = 0; round < ROUNDS * 3; ++round)
	{
		const core::Vec3 axis = RandomUnitVector(random);
		// Angles up to a full turn reach every branch of Mat4ToQuat (positive trace, and each of the three largest diagonals).
		const f32 angle = random.Range(0.0f, 2.0f * core::PI);
		const core::Quat q = core::QuatFromAxisAngle(axis, angle);
		const core::Quat back = core::Mat4ToQuat(core::QuatToMat4(q));
		const f32 same = std::fabs(q.x - back.x) + std::fabs(q.y - back.y) + std::fabs(q.z - back.z) + std::fabs(q.w - back.w);

		const f32 negated =
			std::fabs(q.x + back.x) + std::fabs(q.y + back.y) + std::fabs(q.z + back.z) + std::fabs(q.w + back.w);

		CHECK(std::fmin(same, negated) <= 1e-4f); // q and -q are the same rotation
		// The matrix built from the recovered quaternion is the same matrix.
		const core::Mat4 again = core::QuatToMat4(back);
		const core::Mat4 original = core::QuatToMat4(q);

		for (u32 i = 0; i < 16; ++i)
		{
			CHECK(std::fabs(again.m_Values[i] - original.m_Values[i]) <= 1e-4f);
		}
	}
}

TEST_CASE("TransposeOfARotationIsItsInverse")
{
	RandomSource random;

	for (u32 round = 0; round < ROUNDS; ++round)
	{
		const core::Mat4 rotation = RandomRotation(random, core::PI);
		const core::Mat4 transposed = core::Transpose(rotation);
		CheckIsIdentity(core::Multiply(transposed, rotation), ROTATION_TOLERANCE * 4.0f);
		core::Mat4 inverse;
		REQUIRE(core::Inverse(rotation, inverse));

		for (u32 i = 0; i < 16; ++i)
		{
			CHECK(std::fabs(inverse.m_Values[i] - transposed.m_Values[i]) <= 1e-4f);
		}

		// Transposing twice returns the matrix, and the SIMD form equals the scalar form exactly (no arithmetic involved).
		const core::Mat4 twice = core::Transpose(transposed);
		const core::Mat4 reference = core::scalar::Transpose(rotation);

		for (u32 i = 0; i < 16; ++i)
		{
			CHECK(twice.m_Values[i] == rotation.m_Values[i]);
			CHECK(transposed.m_Values[i] == reference.m_Values[i]);
		}
	}
}

TEST_CASE("PerspectiveMapsNearToDepthZeroAndFarToDepthOne")
{
	RandomSource random;

	for (u32 round = 0; round < ROUNDS; ++round)
	{
		const f32 nearPlane = random.Range(0.05f, 2.0f);
		const f32 farPlane = random.Range(10.0f, 500.0f);
		const core::Mat4 projection =
			core::Perspective(random.Range(0.3f, 2.2f), random.Range(0.5f, 2.5f), nearPlane, farPlane);

		const core::Vec3 onNear = core::ProjectPoint
		(
			projection,
			{
				.x = 0.0f,
				.y = 0.0f,
				.z = -nearPlane,
			}
		);

		const core::Vec3 onFar = core::ProjectPoint
		(
			projection,
			{
				.x = 0.0f,
				.y = 0.0f,
				.z = -farPlane,
			}
		);

		CHECK(std::fabs(onNear.z - 0.0f) <= 1e-4f);
		CHECK(std::fabs(onFar.z - 1.0f) <= 1e-4f);
		CHECK(std::fabs(onNear.x) <= 1e-6f); // the view axis stays in the middle of the screen
		CHECK(std::fabs(onFar.y) <= 1e-6f);
		// Depth grows with distance.
		const core::Vec3 middle = core::ProjectPoint
		(
			projection,
			{
				.x = 0.0f,
				.y = 0.0f,
				.z = -0.5f * (nearPlane + farPlane),
			}
		);

		CHECK(middle.z > onNear.z);
		CHECK(middle.z < onFar.z);
	}
}

TEST_CASE("OrthographicMapsNearToDepthZeroAndFarToDepthOne")
{
	RandomSource random;

	for (u32 round = 0; round < ROUNDS; ++round)
	{
		const f32 nearPlane = random.Range(0.05f, 2.0f);
		const f32 farPlane = random.Range(10.0f, 500.0f);
		const f32 left = random.Range(-20.0f, -1.0f);
		const f32 right = random.Range(1.0f, 20.0f);
		const f32 bottom = random.Range(-20.0f, -1.0f);
		const f32 top = random.Range(1.0f, 20.0f);
		const core::Mat4 projection = core::Orthographic(left, right, bottom, top, nearPlane, farPlane);
		CHECK(std::fabs(core::ProjectPoint(projection, { left, bottom, -nearPlane }).z - 0.0f) <= 1e-4f);
		CHECK(std::fabs(core::ProjectPoint(projection, { right, top, -farPlane }).z - 1.0f) <= 1e-4f);
		const core::Vec3 corner = core::ProjectPoint
		(
			projection,
			{
				.x = left,
				.y = bottom,
				.z = -nearPlane,
			}
		);

		// the box corner lands on the corner of clip space
		CHECK(std::fabs(corner.x + 1.0f) <= 1e-5f);

		CHECK(std::fabs(corner.y + 1.0f) <= 1e-5f);
	}
}

TEST_CASE("FrustumPlanesContainTheirCornerPoints")
{
	RandomSource random;

	for (u32 round = 0; round < ROUNDS; ++round)
	{
		const core::Vec3 eye =
		{
			.x = random.Range(-10, 10),
			.y = random.Range(-10, 10),
			.z = random.Range(-10, 10),
		};

		const core::Vec3 target = eye + RandomUnitVector(random) * random.Range(1.0f, 5.0f);
		const core::Vec3 up =
		{
			.x = 0.0f,
			.y = 1.0f,
			.z = 0.0f,
		};

		if (core::Length(core::Cross(core::Normalize(target - eye), up)) < 0.2f)
		{
			continue; // looking nearly straight up or down: the look-at basis is poorly conditioned
		}

		const core::Mat4 viewProjection = core::Multiply
		(
			core::Perspective(random.Range(0.5f, 1.8f), random.Range(0.7f, 2.0f), 0.5f, 50.0f),
			core::LookAt(eye, target, up)
		);

		const core::Frustum frustum = core::ExtractFrustum(viewProjection);
		core::Mat4 inverse;
		REQUIRE(core::Inverse(viewProjection, inverse));

		for (u32 corner = 0; corner < 8; ++corner)
		{
			const core::Vec4 clip =
			{
				.x = (corner & 1u) ? 1.0f : -1.0f,
				.y = (corner & 2u) ? 1.0f : -1.0f,
				.z = (corner & 4u) ? 1.0f : 0.0f,
				.w = 1.0f,
			};

			const core::Vec4 world = core::Multiply(inverse, clip);
			const core::Vec3 point =
			{
				.x = world.x / world.w,
				.y = world.y / world.w,
				.z = world.z / world.w,
			};

			u32 planesThrough = 0;

			for (const auto& plane : frustum.m_Planes)
			{
				const f32 distance = plane[0] * point.x + plane[1] * point.y + plane[2] * point.z + plane[3];
				CHECK(distance >= -CORNER_TOLERANCE); // inside or on every plane
				planesThrough += std::fabs(distance) <= CORNER_TOLERANCE ? 1u : 0u;
			}

			CHECK(planesThrough == 3); // a corner is where exactly three planes meet
			CHECK(core::IsSphereInFrustum(frustum, { point, 0.01f }));
		}

		// The eye is outside (behind the near plane), the point halfway along the view axis is inside.
		CHECK_FALSE(core::IsSphereInFrustum(frustum, { eye, 0.01f }));
		const core::Vec3 forward = core::Normalize(target - eye);
		CHECK(core::IsSphereInFrustum(frustum, { eye + forward * 10.0f, 0.01f }));
	}
}
