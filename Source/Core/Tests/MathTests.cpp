// Source/Core/Tests/MathTests.cpp
// Vector, matrix and frustum math: products, look-at, perspective depth range, sphere culling.

#include "doctest/doctest.h"

#include "Core/Math.h"


TEST_CASE("CrossAndDotOfAxes")
{
	const core::Vec3 z = core::Cross
	(
		{
			.x = 1,
			.y = 0,
			.z = 0,
		},
		{
			.x = 0,
			.y = 1,
			.z = 0,
		}
	);

	CHECK((z.x == 0.0f && z.y == 0.0f && z.z == 1.0f));
	CHECK(core::Dot({ 1, 2, 3 }, { 4, 5, 6 }) == 32.0f);
	CHECK(core::Length(core::Normalize({ 0, 3, 4 })) == doctest::Approx(1.0f));
	CHECK(core::Length(core::Normalize({})) == 0.0f);
}

TEST_CASE("MultiplyIdentityAndAffineRoundTrip")
{
	const core::Affine a = core::MakeAffine
	(
		{
			.x = 1,
			.y = 2,
			.z = 3,
		},
		0.5f,
		2.0f
	);

	const core::Mat4 product = core::Multiply(core::Mat4{}, core::ToMat4(a));

	for (u32 i = 0; i < 12; ++i)
	{
		CHECK(product.m_Values[i] == core::ToMat4(a).m_Values[i]);
	}

	const core::Vec3 p = core::TransformPoint
	(
		core::ToAffine(product),
		{
			.x = 0,
			.y = 0,
			.z = 0,
		}
	);

	CHECK((p.x == 1.0f && p.y == 2.0f && p.z == 3.0f));
	CHECK(core::MaxAxisScale(a) == doctest::Approx(2.0f));
}

TEST_CASE("LinearDeterminantIsTheVolumeScaleAndNegativeWhenMirrored")
{
	core::Affine a = core::MakeAffine
	(
		{
			.x = 5,
			.y = 6,
			.z = 7,
		},
		0.7f,
		2.0f
	); // the translation plays no part

	CHECK(core::LinearDeterminant(a) == doctest::Approx(8.0f));
	a.m_Values[0] = -a.m_Values[0]; // mirror x
	a.m_Values[4] = -a.m_Values[4];
	a.m_Values[8] = -a.m_Values[8];
	CHECK(core::LinearDeterminant(a) == doctest::Approx(-8.0f));
}

TEST_CASE("FrustumKeepsVisibleSpheresAndRejectsOthers")
{
	const core::Vec3 eye =
	{
		.x = 0,
		.y = 0,
		.z = 10,
	};

	const core::Frustum frustum = core::ExtractFrustum(core::Multiply
	(
		core::Perspective(core::PI * 0.5f, 1.0f, 0.1f, 100.0f),
		core::LookAt
		(
			eye,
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

	CHECK(core::IsSphereInFrustum
	(
		frustum,
		{
			{ 0, 0, 0 },
			1.0f,
		}
	));

	CHECK_FALSE(core::IsSphereInFrustum
	(
		frustum,
		{
			{ 0, 0, 200 },
			1.0f,
		}
	));

	CHECK_FALSE(core::IsSphereInFrustum
	(
		frustum,
		{
			{ 500, 0, 0 },
			1.0f,
		}
	));

	CHECK(core::IsSphereInFrustum
	(
		frustum,
		core::TransformSphere
		(
			{
				{ 0, 0, 0 },
				1.0f,
			},
			core::MakeAffine({ 0, 0, 0 }, 0.0f, 3.0f)
		)
	));
}
