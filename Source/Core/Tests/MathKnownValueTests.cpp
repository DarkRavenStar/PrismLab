// Source/Core/Tests/MathKnownValueTests.cpp
// Hand-derived known values of Math.h in our conventions: matrices stored as rows (m_Values[row * 4 + column]), column
// vectors (clip = M * p), right-handed view space looking down -Z, clip depth 0 (near) to 1 (far). Every table carries the
// derivation next to it, so a reader can re-derive a value with pencil and paper instead of trusting the code under test.

#include <cmath>

#include "doctest/doctest.h"

#include "Core/Math.h"

namespace
{
	constexpr f32 EXACT = 1e-7f; // values that are sums and products of small binary fractions
	constexpr f32 TRIG = 1e-6f; // values that involve tan(pi / 4), sin or cos of a float angle

	void CheckMatrix(const core::Mat4& m, const f32 (&expected)[16], f32 tolerance)
	{
		for (u32 i = 0; i < 16; ++i)
		{
			INFO("element " << i << " (row " << i / 4 << ", column " << i % 4 << ")");
			CHECK(std::fabs(m.m_Values[i] - expected[i]) <= tolerance);
		}
	}
} // namespace

TEST_CASE("KnownPerspectiveMatrixSquare")
{
	// Perspective(fov 90 degrees, aspect 1, near 1, far 3).
	//   t = 1 / tan(fov / 2) = 1 / tan(45 degrees) = 1;  range = near - far = -2.
	//   row 0: t / aspect = 1 on the diagonal;  row 1: t = 1.
	//   row 2: far / range = 3 / -2 = -1.5 and near * far / range = 3 / -2 = -1.5  (depth = (-1.5 z - 1.5) / -z).
	//   row 3: (0, 0, -1, 0) copies -z into w for the perspective divide.
	// Check of the depth row: z = -1 (near) -> -1.5 * -1 - 1.5 = 0 over w = 1 -> 0;  z = -3 (far) -> 4.5 - 1.5 = 3 over w = 3 ->
	// 1.
	const f32 expected[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1.5f, -1.5f, 0, 0, -1, 0 };
	CheckMatrix(core::Perspective(core::PI * 0.5f, 1.0f, 1.0f, 3.0f), expected, TRIG);
}

TEST_CASE("KnownPerspectiveMatrixWide")
{
	// Perspective(fov 90 degrees, aspect 2, near 0.5, far 2.5).
	//   t = 1;  range = 0.5 - 2.5 = -2.
	//   row 0: t / aspect = 0.5;  row 1: 1.
	//   row 2: far / range = 2.5 / -2 = -1.25;  near * far / range = 0.5 * 2.5 / -2 = -0.625.
	//   row 3: (0, 0, -1, 0).
	const f32 expected[16] = { 0.5f, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1.25f, -0.625f, 0, 0, -1, 0 };
	CheckMatrix(core::Perspective(core::PI * 0.5f, 2.0f, 0.5f, 2.5f), expected, TRIG);
}

TEST_CASE("KnownProjectedPoint")
{
	// With the first perspective above, the point (1, 1, -2) is at distance 2 along the view axis:
	//   clip x = 1 * 1 = 1, clip y = 1, clip z = -1.5 * -2 - 1.5 = 1.5, clip w = -z = 2.
	//   Divide by w: (0.5, 0.5, 0.75).
	const core::Vec3 p = core::ProjectPoint
	(
		core::Perspective(core::PI * 0.5f, 1.0f, 1.0f, 3.0f),
		{
			.x = 1.0f,
			.y = 1.0f,
			.z = -2.0f,
		}
	);

	CHECK(std::fabs(p.x - 0.5f) <= TRIG);
	CHECK(std::fabs(p.y - 0.5f) <= TRIG);
	CHECK(std::fabs(p.z - 0.75f) <= TRIG);
}

TEST_CASE("KnownOrthographicMatrixSymmetric")
{
	// Orthographic(left -2, right 2, bottom -1, top 1, near 1, far 5).
	//   width = 4, height = 2, depth = near - far = -4.
	//   x: 2 / width = 0.5, offset -(right + left) / width = -0 / 4 = 0.
	//   y: 2 / height = 1, offset -(top + bottom) / height = 0.
	//   z: 1 / depth = -0.25, offset near / depth = 1 / -4 = -0.25.
	// Check: z = -1 -> -0.25 * -1 - 0.25 = 0;  z = -5 -> 1.25 - 0.25 = 1.  The bottom row is (0, 0, 0, 1) (no divide).
	const f32 expected[16] = { 0.5f, 0, 0, 0, 0, 1, 0, 0, 0, 0, -0.25f, -0.25f, 0, 0, 0, 1 };
	CheckMatrix(core::Orthographic(-2.0f, 2.0f, -1.0f, 1.0f, 1.0f, 5.0f), expected, EXACT);
}

TEST_CASE("KnownOrthographicMatrixOffCentre")
{
	// Orthographic(left 0, right 4, bottom 0, top 2, near 1, far 5): width 4, height 2, depth -4.
	//   x: 2 / 4 = 0.5, offset -(4 + 0) / 4 = -1 (the box centre x = 2 maps to 0.5 * 2 - 1 = 0).
	//   y: 2 / 2 = 1, offset -(2 + 0) / 2 = -1 (centre y = 1 maps to 0).
	//   z as before: -0.25 and -0.25.
	const f32 expected[16] = { 0.5f, 0, 0, -1, 0, 1, 0, -1, 0, 0, -0.25f, -0.25f, 0, 0, 0, 1 };
	CheckMatrix(core::Orthographic(0.0f, 4.0f, 0.0f, 2.0f, 1.0f, 5.0f), expected, EXACT);
}

TEST_CASE("KnownLookAtMatrices")
{
	{
		// Eye (0, 0, 5) looking at the origin, up +y.
		//   f = normalize(target - eye) = (0, 0, -1).
		//   s = normalize(cross(f, up)) = cross((0, 0, -1), (0, 1, 0)) = (0 * 0 - (-1) * 1, (-1) * 0 - 0 * 0, 0 * 1 - 0 * 0) = (1, 0,
		// 0).
		//   u = cross(s, f) = cross((1, 0, 0), (0, 0, -1)) = (0 * -1 - 0 * 0, 0 * 0 - 1 * -1, 0) = (0, 1, 0).
		//   rows: (s, -dot(s, eye)) = (1, 0, 0, 0);  (u, -dot(u, eye)) = (0, 1, 0, 0);  (-f, dot(f, eye)) = (0, 0, 1, -5);  (0, 0, 0,
		// 1).
		// The world origin lands at view z = -5 (five units in front of the camera), the eye at the view origin.
		const f32 expected[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, -5, 0, 0, 0, 1 };
		CheckMatrix
		(
			core::LookAt
			(
				{
					.x = 0,
					.y = 0,
					.z = 5,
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
			),
			expected,
			EXACT
		);
	}
	{
		// Eye (2, 0, 0) looking at the origin, up +y: the camera looks along -x.
		//   f = (-1, 0, 0).  s = cross(f, up) = cross((-1, 0, 0), (0, 1, 0)) = (0 * 0 - 0 * 1, 0 * 0 - (-1) * 0, (-1) * 1 - 0 * 0) =
		// (0, 0, -1).
		//   u = cross(s, f) = cross((0, 0, -1), (-1, 0, 0)) = (0 * 0 - (-1) * 0, (-1) * (-1) - 0 * 0, 0 * 0 - 0 * (-1)) = (0, 1, 0).
		//   rows: (0, 0, -1, -dot(s, eye) = 0);  (0, 1, 0, 0);  (-f = (1, 0, 0), dot(f, eye) = -2);  (0, 0, 0, 1).
		// The world origin lands at view (0, 0, -2): two units in front.  World -z (to the right of the eye) lands at view +x.
		const f32 expected[16] = { 0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, -2, 0, 0, 0, 1 };
		const core::Mat4 view = core::LookAt
		(
			{
				.x = 2,
				.y = 0,
				.z = 0,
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
		);

		CheckMatrix(view, expected, EXACT);
		const core::Vec4 origin = core::Multiply
		(
			view,
			core::Vec4{
				.x = 0,
				.y = 0,
				.z = 0,
				.w = 1,
			}
		);

		CHECK((origin.x == 0.0f && origin.y == 0.0f && origin.z == -2.0f && origin.w == 1.0f));
	}
	{
		// Eye at the origin looking down -z: the view matrix is the identity (this is the definition of view space).
		const f32 expected[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
		CheckMatrix
		(
			core::LookAt
			(
				{
					.x = 0,
					.y = 0,
					.z = 0,
				},
				{
					.x = 0,
					.y = 0,
					.z = -1,
				},
				{
					.x = 0,
					.y = 1,
					.z = 0,
				}
			),
			expected,
			EXACT
		);
	}
}

TEST_CASE("KnownProductsAndTransforms")
{
	// Translations add: T(1, 2, 3) * T(4, 5, 6) = T(5, 7, 9) (the translation is column 3 of rows 0 to 2).
	core::Mat4 a;
	a.m_Values[3] = 1.0f;
	a.m_Values[7] = 2.0f;
	a.m_Values[11] = 3.0f;
	core::Mat4 b;
	b.m_Values[3] = 4.0f;
	b.m_Values[7] = 5.0f;
	b.m_Values[11] = 6.0f;
	const f32 sum[16] = { 1, 0, 0, 5, 0, 1, 0, 7, 0, 0, 1, 9, 0, 0, 0, 1 };
	CheckMatrix(core::Multiply(a, b), sum, 0.0f);
	// A scale followed by a translation applied to a point: M = T * S with S = diag(2, 3, 4), T = T(1, 2, 3).
	//   M * (1, 1, 1, 1) = (2 + 1, 3 + 2, 4 + 3, 1) = (3, 5, 7, 1).
	core::Mat4 scale;
	scale.m_Values[0] = 2.0f;
	scale.m_Values[5] = 3.0f;
	scale.m_Values[10] = 4.0f;
	const core::Vec4 moved = core::Multiply
	(
		core::Multiply(a, scale),
		core::Vec4{
			.x = 1,
			.y = 1,
			.z = 1,
			.w = 1,
		}
	);

	CHECK((moved.x == 3.0f && moved.y == 5.0f && moved.z == 7.0f && moved.w == 1.0f));
	// The same through the affine form: Compose(T, S) applied to (1, 1, 1).
	const core::Vec3 p = core::TransformPoint
	(
		core::Compose(core::ToAffine(a), core::ToAffine(scale)),
		{
			.x = 1,
			.y = 1,
			.z = 1,
		}
	);

	CHECK((p.x == 3.0f && p.y == 5.0f && p.z == 7.0f));
}

TEST_CASE("KnownRotations")
{
	// A rotation about +y by 90 degrees (right-handed) takes +x to -z and +z to +x.
	//   MakeAffine uses rows (c, 0, s), (0, 1, 0), (-s, 0, c) with c = cos 90 = 0 and s = sin 90 = 1; column 0 = (c, 0, -s) = (0,
	// 0, -1).
	const core::Vec3 x = core::TransformPoint
	(
		core::MakeAffine
		(
			{
				.x = 0,
				.y = 0,
				.z = 0,
			},
			core::PI * 0.5f,
			1.0f
		),
		{
			.x = 1,
			.y = 0,
			.z = 0,
		}
	);

	CHECK(std::fabs(x.x) <= TRIG);
	CHECK(std::fabs(x.y) <= TRIG);
	CHECK(std::fabs(x.z + 1.0f) <= TRIG);
	// The quaternion of that rotation: axis (0, 1, 0), half angle 45 degrees: (0, sin 45, 0, cos 45) = (0, 0.70710678, 0,
	// 0.70710678).
	const core::Quat q = core::QuatFromAxisAngle
	(
		{
			.x = 0,
			.y = 1,
			.z = 0,
		},
		core::PI * 0.5f
	);

	CHECK(std::fabs(q.x) <= TRIG);
	CHECK(std::fabs(q.y - 0.70710678f) <= TRIG);
	CHECK(std::fabs(q.z) <= TRIG);
	CHECK(std::fabs(q.w - 0.70710678f) <= TRIG);
	// Its matrix from the standard formula with x = z = 0, y = w = 0.70710678 (yy = 0.5, yw = 0.5):
	//   row 0: (1 - 2 * (yy + zz), 2 * (xy - zw), 2 * (xz + yw)) = (0, 0, 1);  row 1: (0, 1, 0);  row 2: (2 * (xz - yw), ...) =
	// (-1, 0, 0).
	const f32 expected[16] = { 0, 0, 1, 0, 0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 0, 1 };
	CheckMatrix(core::QuatToMat4(q), expected, TRIG);
	// And the identity quaternion gives the identity matrix.
	const f32 identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	CheckMatrix(core::QuatToMat4(core::Quat{}), identity, 0.0f);
}

TEST_CASE("KnownFrustumPlanesAndSphereCases")
{
	// Frustum of Perspective(fov 90, aspect 1, near 1, far 3) seen from the origin down -z (view matrix = identity).
	// ExtractFrustum adds and subtracts rows of the matrix (rows: (1, 0, 0, 0), (0, 1, 0, 0), (0, 0, -1.5, -1.5), (0, 0, -1, 0)):
	//   left   = row3 + row0 = (1, 0, -1, 0)      -> normalized by sqrt(2): (0.70710678, 0, -0.70710678, 0)
	//   right  = row3 - row0 = (-1, 0, -1, 0)     -> (-0.70710678, 0, -0.70710678, 0)
	//   bottom = row3 + row1 = (0, 1, -1, 0)      -> (0, 0.70710678, -0.70710678, 0)
	//   top    = row3 - row1 = (0, -1, -1, 0)     -> (0, -0.70710678, -0.70710678, 0)
	//   near   = row2        = (0, 0, -1.5, -1.5) -> divide by 1.5: (0, 0, -1, -1)       (inside: -z - 1 >= 0, i.e. z <= -1)
	//   far    = row3 - row2 = (0, 0, 0.5, 1.5)   -> divide by 0.5: (0, 0, 1, 3)         (inside: z + 3 >= 0, i.e. z >= -3)
	const core::Frustum frustum = core::ExtractFrustum(core::Multiply
	(
		core::Perspective(core::PI * 0.5f, 1.0f, 1.0f, 3.0f),
		core::LookAt
		(
			{
				.x = 0,
				.y = 0,
				.z = 0,
			},
			{
				.x = 0,
				.y = 0,
				.z = -1,
			},
			{
				.x = 0,
				.y = 1,
				.z = 0,
			}
		)
	));

	const f32 h = 0.70710678f;
	const f32 expectedPlanes[6][4] =
	{ { h, 0, -h, 0 },
	{ -h, 0, -h, 0 },
	{ 0, h, -h, 0 },
									   { 0, -h, -h, 0 },
									   { 0, 0, -1, -1 },
									   { 0, 0, 1, 3 } };

	for (u32 plane = 0; plane < 6; ++plane)
	{
		for (u32 c = 0; c < 4; ++c)
		{
			INFO("plane " << plane << " component " << c);
			CHECK(std::fabs(frustum.m_Planes[plane][c] - expectedPlanes[plane][c]) <= TRIG);
		}
	}

	// Sphere cases (centre, radius) -> inside? The distance to a plane is n . c + d; a sphere is kept when it is >= -radius.
	//   (0, 0, -2) r 0.1       : inside everything (left plane: (0 + 2) * 0.7071 = 1.41 >= 0).
	//   (-5, 0, -2) r 0.1      : left plane: (-5 + 2) * 0.7071 = -2.12 < -0.1 -> outside.
	//   (0, 0, -0.5) r 0.1     : near plane: -z - 1 = -0.5 < -0.1 -> outside (in front of the near plane's inside half-space).
	//   (0, 0, -0.95) r 0.1    : near plane: 0.95 - 1 = -0.05 >= -0.1 -> inside (the sphere crosses the near plane).
	//   (0, 0, -3.05) r 0.1    : far plane: -3.05 + 3 = -0.05 >= -0.1 -> inside (crosses the far plane).
	//   (0, 0, -3.5) r 0.1     : far plane: -0.5 < -0.1 -> outside.
	//   (0, 5, -2) r 0.1       : top plane: -0.7071 * 5 + 0.7071 * 2 = -2.12 -> outside.
	//   (1.9, 0, -2) r 0.1     : right plane: (-1.9 + 2) * 0.7071 = 0.07 -> inside (just inside the right edge).
	struct Case
	{
		core::Sphere m_Sphere;
		bool m_IsInside;
	};
	const Case cases[] =
	{ {
							   .m_Sphere=
							   {
								   .m_Center=
								   {
								       .x=0,
								       .y=0,
								       .z=-2,
								   },
								   .m_Radius=0.1f,
							   },
							   .m_IsInside=true,
						   },
						   {
							   .m_Sphere=
							   {
								   .m_Center=
								   {
								       .x=-5,
								       .y=0,
								       .z=-2,
								   },
								   .m_Radius=0.1f,
							   },
							   .m_IsInside=false,
						   },
						   {
							   .m_Sphere=
							   {
								   .m_Center=
								   {
								       .x=0,
								       .y=0,
								       .z=-0.5f,
								   },
								   .m_Radius=0.1f,
							   },
							   .m_IsInside=false,
						   },
						   {
							   .m_Sphere=
							   {
								   .m_Center=
								   {
								       .x=0,
								       .y=0,
								       .z=-0.95f,
								   },
								   .m_Radius=0.1f,
							   },
							   .m_IsInside=true,
						   },
						   {
							   .m_Sphere=
							   {
								   .m_Center=
								   {
								       .x=0,
								       .y=0,
								       .z=-3.05f,
								   },
								   .m_Radius=0.1f,
							   },
							   .m_IsInside=true,
						   },
						   {
							   .m_Sphere=
							   {
								   .m_Center=
								   {
								       .x=0,
								       .y=0,
								       .z=-3.5f,
								   },
								   .m_Radius=0.1f,
							   },
							   .m_IsInside=false,
						   },
						   {
							   .m_Sphere=
							   {
								   .m_Center=
								   {
								       .x=0,
								       .y=5,
								       .z=-2,
								   },
								   .m_Radius=0.1f,
							   },
							   .m_IsInside=false,
						   },
						   {
							   .m_Sphere=
							   {
								   .m_Center=
								   {
								       .x=1.9f,
								       .y=0,
								       .z=-2,
								   },
								   .m_Radius=0.1f,
							   },
							   .m_IsInside=true,
						   } };

	for (const Case& test : cases)
	{
		CHECK(core::IsSphereInFrustum(frustum, test.m_Sphere) == test.m_IsInside);
		// The batch culling function must agree (it uses d + r >= 0; none of the cases is within rounding of a plane).
		const f32 x = test.m_Sphere.m_Center.x;
		const f32 y = test.m_Sphere.m_Center.y;
		const f32 z = test.m_Sphere.m_Center.z;
		const f32 r = test.m_Sphere.m_Radius;
		u32 row = 0;
		CHECK((core::CullSpheres(frustum, &x, &y, &z, &r, nullptr, 0, 1, &row) == 1) == test.m_IsInside);
	}
}
