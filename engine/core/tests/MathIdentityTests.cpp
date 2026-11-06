// engine/core/tests/MathIdentityTests.cpp
// Mathematical identities of Math.h on random inputs, independent of any other implementation: a matrix times its inverse is
// the identity, rotations keep lengths and angles, quaternion -> matrix -> quaternion returns the rotation, the transpose of
// a rotation is its inverse, a projection maps the near plane to depth 0 and the far plane to depth 1, and the frustum planes
// contain the frustum's corner points. Tolerances are absolute and chosen for 32-bit floats with values of order 1 to 100.
#include <cmath>

#include <core/Math.h>
#include <doctest/doctest.h>

using namespace core;

namespace
{
constexpr u32 ROUNDS = 300;
constexpr f32 IDENTITY_TOLERANCE = 2e-4f;  // M * Inverse(M) entries: conditioning of the random matrices below keeps this safe
constexpr f32 ROTATION_TOLERANCE = 2e-5f;  // relative: a rotation matrix of unit quaternion, a few ULP per element
constexpr f32 CORNER_TOLERANCE = 5e-3f;  // frustum corners are up to ~50 units away and come from a float inverse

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
        return low + (high - low) * (static_cast<f32>(Next() >> 8) / static_cast<f32>(1u << 24));
    }
};

Vec3 RandomUnitVector(RandomSource& random)
{
    for (;;)
    {
        const Vec3 v = { random.Range(-1, 1), random.Range(-1, 1), random.Range(-1, 1) };
        const f32 length = Length(v);
        if (length > 0.1f && length <= 1.0f)
        {
            return v * (1.0f / length);
        }
    }
}

Mat4 RandomRotation(RandomSource& random, f32 maxAngle)
{
    return QuatToMat4(QuatFromAxisAngle(RandomUnitVector(random), random.Range(0.0f, maxAngle)));
}

// A random matrix that is safely invertible: a rotation, a scale between 0.5 and 3 per axis, and a translation.
Mat4 RandomInvertible(RandomSource& random)
{
    Mat4 scale;
    scale.m_Values[0] = random.Range(0.5f, 3.0f);
    scale.m_Values[5] = random.Range(0.5f, 3.0f);
    scale.m_Values[10] = random.Range(0.5f, 3.0f);
    Mat4 translation;
    translation.m_Values[3] = random.Range(-20.0f, 20.0f);
    translation.m_Values[7] = random.Range(-20.0f, 20.0f);
    translation.m_Values[11] = random.Range(-20.0f, 20.0f);
    return Multiply(translation, Multiply(RandomRotation(random, PI), scale));
}

Vec3 RotateDirection(const Mat4& m, Vec3 v)
{
    const Vec4 result = Multiply(m, Vec4{ v.m_X, v.m_Y, v.m_Z, 0.0f });
    return { result.m_X, result.m_Y, result.m_Z };
}

void CheckIsIdentity(const Mat4& m, f32 tolerance)
{
    for (u32 row = 0; row < 4; ++row)
    {
        for (u32 column = 0; column < 4; ++column)
        {
            CHECK(std::fabs(m.m_Values[row * 4 + column] - (row == column ? 1.0f : 0.0f)) <= tolerance);
        }
    }
}
}  // namespace

TEST_CASE("InverseTimesMatrixIsIdentity")
{
    RandomSource random;
    for (u32 round = 0; round < ROUNDS; ++round)
    {
        const Mat4 m = RandomInvertible(random);
        Mat4 inverse;
        REQUIRE(Inverse(m, inverse));
        CheckIsIdentity(Multiply(m, inverse), IDENTITY_TOLERANCE);
        CheckIsIdentity(Multiply(inverse, m), IDENTITY_TOLERANCE);
    }
}

TEST_CASE("InverseOfProjectionTimesProjectionIsIdentity")
{
    RandomSource random;
    for (u32 round = 0; round < ROUNDS; ++round)
    {
        const Mat4 projection = Perspective(random.Range(0.4f, 2.0f), random.Range(0.5f, 2.5f), random.Range(0.1f, 1.0f),
                                            random.Range(20.0f, 200.0f));
        Mat4 inverse;
        REQUIRE(Inverse(projection, inverse));
        CheckIsIdentity(Multiply(projection, inverse), IDENTITY_TOLERANCE);
    }
}

TEST_CASE("InverseReportsSingularMatrices")
{
    Mat4 zeroRow;
    zeroRow.m_Values[5] = 0.0f;  // the second row becomes zero
    Mat4 untouched;
    untouched.m_Values[0] = 7.0f;
    Mat4 out = untouched;
    CHECK_FALSE(Inverse(zeroRow, out));
    CHECK(out.m_Values[0] == 7.0f);  // out is left as it was
    Mat4 duplicated;
    for (u32 column = 0; column < 4; ++column)
    {
        duplicated.m_Values[4 + column] = duplicated.m_Values[column];  // row 1 = row 0
    }
    CHECK_FALSE(Inverse(duplicated, out));
    Mat4 notANumber;
    notANumber.m_Values[10] = std::nanf("");
    CHECK_FALSE(Inverse(notANumber, out));
}

TEST_CASE("RotationsKeepLengthsAndAngles")
{
    RandomSource random;
    for (u32 round = 0; round < ROUNDS; ++round)
    {
        const Mat4 rotation = RandomRotation(random, PI);
        const Vec3 a = { random.Range(-9, 9), random.Range(-9, 9), random.Range(-9, 9) };
        const Vec3 b = { random.Range(-9, 9), random.Range(-9, 9), random.Range(-9, 9) };
        const Vec3 ra = RotateDirection(rotation, a);
        const Vec3 rb = RotateDirection(rotation, b);
        const f32 scale = Length(a) * Length(b);
        CHECK(std::fabs(Length(ra) - Length(a)) <= ROTATION_TOLERANCE * Length(a));
        CHECK(std::fabs(Dot(ra, rb) - Dot(a, b)) <= ROTATION_TOLERANCE * scale);  // equal dot products = equal angles
        const Vec3 crossBefore = Cross(a, b);
        const Vec3 crossAfter = Cross(ra, rb);
        const Vec3 rotatedCross = RotateDirection(rotation, crossBefore);  // handedness is preserved (determinant +1)
        CHECK(Length(crossAfter - rotatedCross) <= ROTATION_TOLERANCE * scale * 4.0f);
    }
}

TEST_CASE("RotationAboutAxisFixesTheAxisAndTurnsRightHanded")
{
    const Mat4 quarterTurnAboutZ = QuatToMat4(QuatFromAxisAngle({ 0, 0, 1 }, PI * 0.5f));
    const Vec3 x = RotateDirection(quarterTurnAboutZ, { 1, 0, 0 });
    CHECK(std::fabs(x.m_X) <= 1e-6f);
    CHECK(std::fabs(x.m_Y - 1.0f) <= 1e-6f);  // x turns towards y: counter-clockwise seen from +z
    const Vec3 z = RotateDirection(quarterTurnAboutZ, { 0, 0, 1 });
    CHECK(std::fabs(z.m_Z - 1.0f) <= 1e-6f);
}

TEST_CASE("QuaternionMatrixQuaternionRoundTrip")
{
    RandomSource random;
    for (u32 round = 0; round < ROUNDS * 3; ++round)
    {
        const Vec3 axis = RandomUnitVector(random);
        // Angles up to a full turn reach every branch of Mat4ToQuat (positive trace, and each of the three largest diagonals).
        const f32 angle = random.Range(0.0f, 2.0f * PI);
        const Quat q = QuatFromAxisAngle(axis, angle);
        const Quat back = Mat4ToQuat(QuatToMat4(q));
        const f32 same = std::fabs(q.m_X - back.m_X) + std::fabs(q.m_Y - back.m_Y) + std::fabs(q.m_Z - back.m_Z) + std::fabs(q.m_W - back.m_W);
        const f32 negated = std::fabs(q.m_X + back.m_X) + std::fabs(q.m_Y + back.m_Y) + std::fabs(q.m_Z + back.m_Z) + std::fabs(q.m_W + back.m_W);
        CHECK(std::fmin(same, negated) <= 1e-4f);  // q and -q are the same rotation
        // The matrix built from the recovered quaternion is the same matrix.
        const Mat4 again = QuatToMat4(back);
        const Mat4 original = QuatToMat4(q);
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
        const Mat4 rotation = RandomRotation(random, PI);
        const Mat4 transposed = Transpose(rotation);
        CheckIsIdentity(Multiply(transposed, rotation), ROTATION_TOLERANCE * 4.0f);
        Mat4 inverse;
        REQUIRE(Inverse(rotation, inverse));
        for (u32 i = 0; i < 16; ++i)
        {
            CHECK(std::fabs(inverse.m_Values[i] - transposed.m_Values[i]) <= 1e-4f);
        }
        // Transposing twice returns the matrix, and the SIMD form equals the scalar form exactly (no arithmetic involved).
        const Mat4 twice = Transpose(transposed);
        const Mat4 reference = scalar::Transpose(rotation);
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
        const Mat4 projection = Perspective(random.Range(0.3f, 2.2f), random.Range(0.5f, 2.5f), nearPlane, farPlane);
        const Vec3 onNear = ProjectPoint(projection, { 0.0f, 0.0f, -nearPlane });
        const Vec3 onFar = ProjectPoint(projection, { 0.0f, 0.0f, -farPlane });
        CHECK(std::fabs(onNear.m_Z - 0.0f) <= 1e-4f);
        CHECK(std::fabs(onFar.m_Z - 1.0f) <= 1e-4f);
        CHECK(std::fabs(onNear.m_X) <= 1e-6f);  // the view axis stays in the middle of the screen
        CHECK(std::fabs(onFar.m_Y) <= 1e-6f);
        // Depth grows with distance.
        const Vec3 middle = ProjectPoint(projection, { 0.0f, 0.0f, -0.5f * (nearPlane + farPlane) });
        CHECK(middle.m_Z > onNear.m_Z);
        CHECK(middle.m_Z < onFar.m_Z);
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
        const Mat4 projection = Orthographic(left, right, bottom, top, nearPlane, farPlane);
        CHECK(std::fabs(ProjectPoint(projection, { left, bottom, -nearPlane }).m_Z - 0.0f) <= 1e-4f);
        CHECK(std::fabs(ProjectPoint(projection, { right, top, -farPlane }).m_Z - 1.0f) <= 1e-4f);
        const Vec3 corner = ProjectPoint(projection, { left, bottom, -nearPlane });
        CHECK(std::fabs(corner.m_X + 1.0f) <= 1e-5f);  // the box corner lands on the corner of clip space
        CHECK(std::fabs(corner.m_Y + 1.0f) <= 1e-5f);
    }
}

TEST_CASE("FrustumPlanesContainTheirCornerPoints")
{
    RandomSource random;
    for (u32 round = 0; round < ROUNDS; ++round)
    {
        const Vec3 eye = { random.Range(-10, 10), random.Range(-10, 10), random.Range(-10, 10) };
        const Vec3 target = eye + RandomUnitVector(random) * random.Range(1.0f, 5.0f);
        const Vec3 up = { 0.0f, 1.0f, 0.0f };
        if (Length(Cross(Normalize(target - eye), up)) < 0.2f)
        {
            continue;  // looking nearly straight up or down: the look-at basis is poorly conditioned
        }
        const Mat4 viewProjection = Multiply(Perspective(random.Range(0.5f, 1.8f), random.Range(0.7f, 2.0f), 0.5f, 50.0f),
                                             LookAt(eye, target, up));
        const Frustum frustum = ExtractFrustum(viewProjection);
        Mat4 inverse;
        REQUIRE(Inverse(viewProjection, inverse));
        for (u32 corner = 0; corner < 8; ++corner)
        {
            const Vec4 clip = { (corner & 1u) ? 1.0f : -1.0f, (corner & 2u) ? 1.0f : -1.0f, (corner & 4u) ? 1.0f : 0.0f, 1.0f };
            const Vec4 world = Multiply(inverse, clip);
            const Vec3 point = { world.m_X / world.m_W, world.m_Y / world.m_W, world.m_Z / world.m_W };
            u32 planesThrough = 0;
            for (const auto& plane : frustum.m_Planes)
            {
                const f32 distance = plane[0] * point.m_X + plane[1] * point.m_Y + plane[2] * point.m_Z + plane[3];
                CHECK(distance >= -CORNER_TOLERANCE);  // inside or on every plane
                planesThrough += std::fabs(distance) <= CORNER_TOLERANCE ? 1u : 0u;
            }
            CHECK(planesThrough == 3);  // a corner is where exactly three planes meet
            CHECK(IsSphereInFrustum(frustum, { point, 0.01f }));
        }
        // The eye is outside (behind the near plane), the point halfway along the view axis is inside.
        CHECK_FALSE(IsSphereInFrustum(frustum, { eye, 0.01f }));
        const Vec3 forward = Normalize(target - eye);
        CHECK(IsSphereInFrustum(frustum, { eye + forward * 10.0f, 0.01f }));
    }
}
