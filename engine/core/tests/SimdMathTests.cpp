// engine/core/tests/SimdMathTests.cpp
// The SIMD paths of Math.h against the scalar reference (core::scalar) on random inputs. Accuracy contract: where the build
// cannot fuse multiply-adds (x86 without FMA, simd::IS_BITWISE_EXACT) the results are equal; elsewhere (NEON, FMA builds) each
// result is within MAX_ULP_OF_MAGNITUDE * FLT_EPSILON * (sum of the absolute values of the terms of its dot product), the
// bound a single changed rounding of the last addition cannot exceed.
#include <cfloat>
#include <cmath>
#include <string>
#include <vector>

#include <core/Math.h>
#include <doctest/doctest.h>

using namespace core;

namespace
{
constexpr f32 MAX_ULP_OF_MAGNITUDE = 4.0f;
constexpr f32 CULL_BOUNDARY_TOLERANCE = 1e-3f;  // a cull decision may differ only for a sphere this close to a plane
constexpr u32 ROUNDS = 200;

struct RandomSource
{
    u32 m_State = 0x12345678u;

    u32 Next()  // xorshift32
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

bool IsClose(f32 simdValue, f32 scalarValue, f32 magnitude)
{
    if (simd::IS_BITWISE_EXACT)
    {
        return simdValue == scalarValue;  // equal values; +0 and -0 count as equal
    }
    return std::fabs(simdValue - scalarValue) <= MAX_ULP_OF_MAGNITUDE * FLT_EPSILON * magnitude;
}

Affine RandomAffine(RandomSource& random)
{
    Affine a;
    for (f32& value : a.m_Values)
    {
        value = random.Range(-4.0f, 4.0f);
    }
    return a;
}

Mat4 RandomMat4(RandomSource& random)
{
    Mat4 m;
    for (f32& value : m.m_Values)
    {
        value = random.Range(-4.0f, 4.0f);
    }
    return m;
}

Vec3 RandomVec3(RandomSource& random, f32 extent)
{
    return { random.Range(-extent, extent), random.Range(-extent, extent), random.Range(-extent, extent) };
}

// Sum of |a * b| of the dot product of one row with a point (x, y, z, 1): the magnitude the error bound scales with.
f32 RowMagnitude(const f32* row, Vec3 p)
{
    return std::fabs(row[0] * p.m_X) + std::fabs(row[1] * p.m_Y) + std::fabs(row[2] * p.m_Z) + std::fabs(row[3]);
}

const u32 COUNTS[] = { 0, 1, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 100, 1001 };

Frustum MakeTestFrustum()
{
    const Mat4 projection = Perspective(PI * 0.4f, 1.6f, 0.5f, 60.0f);
    return ExtractFrustum(Multiply(projection, LookAt({ 3, 2, 30 }, { 0, 0, 0 }, { 0, 1, 0 })));
}

// Smallest |distance + radius| over the planes: how close a sphere is to flipping a cull decision.
f32 BoundaryMargin(const Frustum& frustum, Vec3 c, f32 radius)
{
    f32 margin = 1e30f;
    for (const auto& plane : frustum.m_Planes)
    {
        margin = std::fmin(margin, std::fabs(plane[0] * c.m_X + plane[1] * c.m_Y + plane[2] * c.m_Z + plane[3] + radius));
    }
    return margin;
}
}  // namespace

TEST_CASE("SimdBackendIsNamed")
{
    MESSAGE("SIMD backend: " << simd::LevelName(simd::ACTIVE_LEVEL) << ", bitwise exact: " << simd::IS_BITWISE_EXACT);
    CHECK(std::string(simd::LevelName(simd::ACTIVE_LEVEL)).size() > 0);
}

TEST_CASE("SimdVectorOperationsMatchScalarMath")
{
    const f32 a[4] = { 1.5f, -2.0f, 0.25f, 8.0f };
    const f32 b[4] = { -0.5f, 4.0f, 0.25f, -8.0f };
    f32 out[4];
    simd::Store(out, simd::Add(simd::Load(a), simd::Load(b)));
    CHECK((out[0] == 1.0f && out[1] == 2.0f && out[2] == 0.5f && out[3] == 0.0f));
    simd::Store(out, simd::Mul(simd::Load(a), simd::Load(b)));
    CHECK((out[0] == -0.75f && out[1] == -8.0f && out[2] == 0.0625f && out[3] == -64.0f));
    simd::Store(out, simd::Abs(simd::Load(b)));
    CHECK((out[0] == 0.5f && out[1] == 4.0f && out[2] == 0.25f && out[3] == 8.0f));
    simd::Store(out, simd::Sqrt(simd::Set(4.0f, 9.0f, 0.0f, 2.25f)));
    CHECK((out[0] == 2.0f && out[1] == 3.0f && out[2] == 0.0f && out[3] == 1.5f));
    // GreaterEqual: lanes 0, 2 and 3 true (1.5 >= -0.5, 0.25 >= 0.25, 8 >= -8); lane 1 false (-2 < 4).
    CHECK(simd::GetComparisonBits(simd::GreaterEqual(simd::Load(a), simd::Load(b))) == 13u);
    simd::Store(out, simd::Select(simd::GreaterEqual(simd::Load(a), simd::Load(b)), simd::SetAllFour(1.0f), simd::SetAllFour(2.0f)));
    CHECK((out[0] == 1.0f && out[1] == 2.0f && out[2] == 1.0f && out[3] == 1.0f));
    simd::Float4 r0 = simd::Set(0, 1, 2, 3);
    simd::Float4 r1 = simd::Set(4, 5, 6, 7);
    simd::Float4 r2 = simd::Set(8, 9, 10, 11);
    simd::Float4 r3 = simd::Set(12, 13, 14, 15);
    simd::TransposeFourByFour(r0, r1, r2, r3);
    simd::Store(out, r1);
    CHECK((out[0] == 1.0f && out[1] == 5.0f && out[2] == 9.0f && out[3] == 13.0f));
    simd::Store(out, r3);
    CHECK((out[0] == 3.0f && out[1] == 7.0f && out[2] == 11.0f && out[3] == 15.0f));
}

TEST_CASE("SimdMat4MultiplyMatchesScalar")
{
    RandomSource random;
    for (u32 round = 0; round < ROUNDS; ++round)
    {
        const Mat4 a = RandomMat4(random);
        const Mat4 b = RandomMat4(random);
        const Mat4 fast = Multiply(a, b);
        const Mat4 reference = scalar::Multiply(a, b);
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
        const Mat4 m = RandomMat4(random);
        const Vec4 v = { random.Range(-9, 9), random.Range(-9, 9), random.Range(-9, 9), random.Range(-9, 9) };
        const Vec4 fast = Multiply(m, v);
        const Vec4 reference = scalar::Multiply(m, v);
        const f32 inputs[4] = { v.m_X, v.m_Y, v.m_Z, v.m_W };
        const f32 fastValues[4] = { fast.m_X, fast.m_Y, fast.m_Z, fast.m_W };
        const f32 referenceValues[4] = { reference.m_X, reference.m_Y, reference.m_Z, reference.m_W };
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
        const Affine outer = RandomAffine(random);
        std::vector<Affine> inners(1 + round % 9);
        for (Affine& inner : inners)
        {
            inner = RandomAffine(random);
        }
        std::vector<Affine> batch = inners;
        ComposeAffines(outer, batch.data(), static_cast<u32>(batch.size()), batch.data());  // in place
        for (size_t i = 0; i < inners.size(); ++i)
        {
            const Affine single = Compose(outer, inners[i]);
            const Affine reference = scalar::Compose(outer, inners[i]);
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
        const Affine a = RandomAffine(random);
        std::vector<f32> x(count), y(count), z(count);
        std::vector<Vec3> points(count);
        for (u32 i = 0; i < count; ++i)
        {
            points[i] = RandomVec3(random, 50.0f);
            x[i] = points[i].m_X;
            y[i] = points[i].m_Y;
            z[i] = points[i].m_Z;
        }
        std::vector<f32> outX(count), outY(count), outZ(count);
        TransformPoints(a, x.data(), y.data(), z.data(), count, outX.data(), outY.data(), outZ.data());
        std::vector<Vec3> outPoints(count);
        TransformPoints(a, points.data(), count, outPoints.data());
        std::vector<f32> inPlaceX = x, inPlaceY = y, inPlaceZ = z;
        TransformPoints(a, inPlaceX.data(), inPlaceY.data(), inPlaceZ.data(), count, inPlaceX.data(), inPlaceY.data(),
                        inPlaceZ.data());
        for (u32 i = 0; i < count; ++i)
        {
            const Vec3 reference = TransformPoint(a, points[i]);
            const f32 magnitudeX = RowMagnitude(a.m_Values, points[i]);
            const f32 magnitudeY = RowMagnitude(a.m_Values + 4, points[i]);
            const f32 magnitudeZ = RowMagnitude(a.m_Values + 8, points[i]);
            CHECK(IsClose(outX[i], reference.m_X, magnitudeX));
            CHECK(IsClose(outY[i], reference.m_Y, magnitudeY));
            CHECK(IsClose(outZ[i], reference.m_Z, magnitudeZ));
            CHECK(IsClose(outPoints[i].m_X, reference.m_X, magnitudeX));
            CHECK(IsClose(outPoints[i].m_Y, reference.m_Y, magnitudeY));
            CHECK(IsClose(outPoints[i].m_Z, reference.m_Z, magnitudeZ));
            CHECK(inPlaceX[i] == outX[i]);
            CHECK(inPlaceY[i] == outY[i]);
            CHECK(inPlaceZ[i] == outZ[i]);
        }
    }
}

TEST_CASE("SimdTransformSphereAndBatchMatchScalar")
{
    RandomSource random;
    for (u32 round = 0; round < ROUNDS; ++round)
    {
        const u32 count = 1 + round % 13;
        std::vector<Sphere> locals(count);
        std::vector<Affine> transforms(count);
        for (u32 i = 0; i < count; ++i)
        {
            locals[i] = { RandomVec3(random, 20.0f), random.Range(0.1f, 5.0f) };
            transforms[i] = RandomAffine(random);
        }
        std::vector<Sphere> batch(count);
        TransformSpheres(locals.data(), transforms.data(), count, batch.data());
        for (u32 i = 0; i < count; ++i)
        {
            const Sphere single = TransformSphere(locals[i], transforms[i]);
            const Sphere reference = scalar::TransformSphere(locals[i], transforms[i]);
            const f32* m = transforms[i].m_Values;
            const f32 scaleMagnitude = std::sqrt(m[0] * m[0] + m[4] * m[4] + m[8] * m[8]) +
                                       std::sqrt(m[1] * m[1] + m[5] * m[5] + m[9] * m[9]) +
                                       std::sqrt(m[2] * m[2] + m[6] * m[6] + m[10] * m[10]);
            const f32 radiusMagnitude = locals[i].m_Radius * scaleMagnitude;
            const Sphere candidates[2] = { single, batch[i] };
            for (const Sphere& candidate : candidates)
            {
                CHECK(IsClose(candidate.m_Center.m_X, reference.m_Center.m_X, RowMagnitude(m, locals[i].m_Center)));
                CHECK(IsClose(candidate.m_Center.m_Y, reference.m_Center.m_Y, RowMagnitude(m + 4, locals[i].m_Center)));
                CHECK(IsClose(candidate.m_Center.m_Z, reference.m_Center.m_Z, RowMagnitude(m + 8, locals[i].m_Center)));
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
        const Affine a = RandomAffine(random);
        const Vec3 corner = RandomVec3(random, 10.0f);
        const Vec3 other = RandomVec3(random, 10.0f);
        const Aabb box = { { std::fmin(corner.m_X, other.m_X), std::fmin(corner.m_Y, other.m_Y), std::fmin(corner.m_Z, other.m_Z) },
                           { std::fmax(corner.m_X, other.m_X), std::fmax(corner.m_Y, other.m_Y), std::fmax(corner.m_Z, other.m_Z) } };
        const Aabb fast = TransformAabb(a, box);
        const Aabb reference = scalar::TransformAabb(a, box);
        const f32 magnitude = 4.0f * 4.0f * 30.0f;  // |matrix| <= 4, |coordinates| <= 10 plus the extent: a generous bound
        CHECK(IsClose(fast.m_Min.m_X, reference.m_Min.m_X, magnitude));
        CHECK(IsClose(fast.m_Min.m_Y, reference.m_Min.m_Y, magnitude));
        CHECK(IsClose(fast.m_Min.m_Z, reference.m_Min.m_Z, magnitude));
        CHECK(IsClose(fast.m_Max.m_X, reference.m_Max.m_X, magnitude));
        CHECK(IsClose(fast.m_Max.m_Y, reference.m_Max.m_Y, magnitude));
        CHECK(IsClose(fast.m_Max.m_Z, reference.m_Max.m_Z, magnitude));
        // Property: every transformed corner lies inside the result (up to rounding).
        for (u32 corners = 0; corners < 8; ++corners)
        {
            const Vec3 p = TransformPoint(a, { (corners & 1u) ? box.m_Max.m_X : box.m_Min.m_X,
                                               (corners & 2u) ? box.m_Max.m_Y : box.m_Min.m_Y,
                                               (corners & 4u) ? box.m_Max.m_Z : box.m_Min.m_Z });
            CHECK(p.m_X >= fast.m_Min.m_X - 1e-3f);
            CHECK(p.m_X <= fast.m_Max.m_X + 1e-3f);
            CHECK(p.m_Y >= fast.m_Min.m_Y - 1e-3f);
            CHECK(p.m_Y <= fast.m_Max.m_Y + 1e-3f);
            CHECK(p.m_Z >= fast.m_Min.m_Z - 1e-3f);
            CHECK(p.m_Z <= fast.m_Max.m_Z + 1e-3f);
        }
    }
}

TEST_CASE("SimdCullSpheresMatchesScalar")
{
    RandomSource random;
    const Frustum frustum = MakeTestFrustum();
    constexpr u32 PASS_BIT = 2;
    for (const u32 count : COUNTS)
    {
        std::vector<f32> x(count), y(count), z(count), radius(count);
        std::vector<u32> passMask(count);
        for (u32 i = 0; i < count; ++i)
        {
            const Vec3 c = RandomVec3(random, 60.0f);
            x[i] = c.m_X;
            y[i] = c.m_Y;
            z[i] = c.m_Z;
            radius[i] = random.Range(0.0f, 4.0f);
            passMask[i] = random.Next() & 3u;
        }
        for (const bool useMask : { false, true })
        {
            const u32* mask = useMask ? passMask.data() : nullptr;
            std::vector<u32> fastRows(count + 1), referenceRows(count + 1);
            const u32 fastCount = CullSpheres(frustum, x.data(), y.data(), z.data(), radius.data(), mask, PASS_BIT, count,
                                              fastRows.data());
            const u32 referenceCount = scalar::CullSpheres(frustum, x.data(), y.data(), z.data(), radius.data(), mask,
                                                           PASS_BIT, count, referenceRows.data());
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
                    CHECK_FALSE(simd::IS_BITWISE_EXACT);
                    CHECK(BoundaryMargin(frustum, { x[i], y[i], z[i] }, radius[i]) < CULL_BOUNDARY_TOLERANCE);
                }
                if (mask != nullptr && inFast[i])
                {
                    CHECK((passMask[i] & PASS_BIT) != 0);
                }
            }
            if (simd::IS_BITWISE_EXACT)
            {
                CHECK(fastCount == referenceCount);
            }
        }
    }
}

TEST_CASE("SimdCullSpheresAgreesWithIsSphereInFrustumAwayFromPlanes")
{
    RandomSource random;
    const Frustum frustum = MakeTestFrustum();
    constexpr u32 COUNT = 500;
    std::vector<f32> x(COUNT), y(COUNT), z(COUNT), radius(COUNT);
    for (u32 i = 0; i < COUNT; ++i)
    {
        const Vec3 c = RandomVec3(random, 60.0f);
        x[i] = c.m_X;
        y[i] = c.m_Y;
        z[i] = c.m_Z;
        radius[i] = random.Range(0.0f, 4.0f);
    }
    std::vector<u32> rows(COUNT);
    const u32 visible = CullSpheres(frustum, x.data(), y.data(), z.data(), radius.data(), nullptr, 0, COUNT, rows.data());
    u32 cursor = 0;
    for (u32 i = 0; i < COUNT; ++i)
    {
        const bool expected = IsSphereInFrustum(frustum, { { x[i], y[i], z[i] }, radius[i] });
        const bool actual = cursor < visible && rows[cursor] == i;
        cursor += actual ? 1u : 0u;
        if (BoundaryMargin(frustum, { x[i], y[i], z[i] }, radius[i]) > CULL_BOUNDARY_TOLERANCE)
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
        const Mat4 m = RandomMat4(random);
        std::vector<Vec4> in(count);
        for (Vec4& v : in)
        {
            v = { random.Range(-9, 9), random.Range(-9, 9), random.Range(-9, 9), random.Range(-9, 9) };
        }
        std::vector<Vec4> out(count), reference(count), inPlace = in;
        TransformVec4s(m, in.data(), count, out.data());
        scalar::TransformVec4s(m, in.data(), count, reference.data());
        TransformVec4s(m, inPlace.data(), count, inPlace.data());
        for (u32 i = 0; i < count; ++i)
        {
            const f32 inputs[4] = { in[i].m_X, in[i].m_Y, in[i].m_Z, in[i].m_W };
            const f32 fast[4] = { out[i].m_X, out[i].m_Y, out[i].m_Z, out[i].m_W };
            const f32 expected[4] = { reference[i].m_X, reference[i].m_Y, reference[i].m_Z, reference[i].m_W };
            const f32 viaMultiply[4] = { Multiply(m, in[i]).m_X, Multiply(m, in[i]).m_Y, Multiply(m, in[i]).m_Z, Multiply(m, in[i]).m_W };
            const f32 inPlaceValues[4] = { inPlace[i].m_X, inPlace[i].m_Y, inPlace[i].m_Z, inPlace[i].m_W };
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
