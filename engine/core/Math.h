// engine/core/Math.h
// Vector, matrix and frustum math. Column-vector convention (clip = M * p), matrices stored as rows (row-major,
// m_Values[row * 4 + column]), right-handed view space looking down -Z, clip depth 0..1 (the SDL GPU / D3D convention).
#pragma once

#include <cmath>

#include <core/BasicTypes.h>
#include <core/Simd.h>

namespace core
{
struct Vec2
{
    f32 x = 0.0f;
    f32 y = 0.0f;
};

inline Vec2 operator+(Vec2 a, Vec2 b)
{
    return { a.x + b.x, a.y + b.y };
}
inline Vec2 operator-(Vec2 a, Vec2 b)
{
    return { a.x - b.x, a.y - b.y };
}
inline Vec2 operator*(Vec2 a, f32 scale)
{
    return { a.x * scale, a.y * scale };
}
inline bool operator==(Vec2 a, Vec2 b)
{
    return a.x == b.x && a.y == b.y;
}

struct Vec3
{
    f32 m_X = 0.0f;
    f32 m_Y = 0.0f;
    f32 m_Z = 0.0f;
};

// 4x4 matrix, row-major: m_V[row * 4 + column].
struct Mat4
{
    f32 m_Values[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
};

// Affine transform: the first three rows of a Mat4 (m_V[row * 4 + column], column 3 = translation). 48 bytes, the
// same layout the instance table keeps and the vertex shader reads.
struct Affine
{
    f32 m_Values[12] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
};

struct Sphere
{
    Vec3 m_Center;
    f32 m_Radius = 0.0f;
};

struct Vec4
{
    f32 m_X = 0.0f;
    f32 m_Y = 0.0f;
    f32 m_Z = 0.0f;
    f32 m_W = 0.0f;
};

// Axis-aligned box by its two corners.
struct Aabb
{
    Vec3 m_Min;
    Vec3 m_Max;
};

constexpr f32 PI = 3.14159265358979f;

inline Vec3 operator+(Vec3 a, Vec3 b)
{
    return { a.m_X + b.m_X, a.m_Y + b.m_Y, a.m_Z + b.m_Z };
}
inline Vec3 operator-(Vec3 a, Vec3 b)
{
    return { a.m_X - b.m_X, a.m_Y - b.m_Y, a.m_Z - b.m_Z };
}
inline Vec3 operator*(Vec3 a, f32 s)
{
    return { a.m_X * s, a.m_Y * s, a.m_Z * s };
}
inline f32 Dot(Vec3 a, Vec3 b)
{
    return a.m_X * b.m_X + a.m_Y * b.m_Y + a.m_Z * b.m_Z;
}
inline f32 Length(Vec3 a)
{
    return std::sqrt(Dot(a, a));
}

inline Vec3 Cross(Vec3 a, Vec3 b)
{
    return { a.m_Y * b.m_Z - a.m_Z * b.m_Y, a.m_Z * b.m_X - a.m_X * b.m_Z, a.m_X * b.m_Y - a.m_Y * b.m_X };
}

inline Vec3 Normalize(Vec3 a)
{
    const f32 length = Length(a);
    return length > 0.0f ? a * (1.0f / length) : Vec3{};
}

inline Mat4 ToMat4(const Affine& a)
{
    Mat4 out;
    for (u32 i = 0; i < 12; ++i)
    {
        out.m_Values[i] = a.m_Values[i];
    }
    return out;
}

inline Affine ToAffine(const Mat4& m)
{
    Affine out;
    for (u32 i = 0; i < 12; ++i)
    {
        out.m_Values[i] = m.m_Values[i];
    }
    return out;
}

inline Vec3 TransformPoint(const Affine& a, Vec3 p)
{
    return { a.m_Values[0] * p.m_X + a.m_Values[1] * p.m_Y + a.m_Values[2] * p.m_Z + a.m_Values[3],
             a.m_Values[4] * p.m_X + a.m_Values[5] * p.m_Y + a.m_Values[6] * p.m_Z + a.m_Values[7],
             a.m_Values[8] * p.m_X + a.m_Values[9] * p.m_Y + a.m_Values[10] * p.m_Z + a.m_Values[11] };
}

// Largest axis scale of the linear part: the factor a bounding sphere radius grows by.
inline f32 MaxAxisScale(const Affine& a)
{
    const f32 sx = Length({ a.m_Values[0], a.m_Values[4], a.m_Values[8] });
    const f32 sy = Length({ a.m_Values[1], a.m_Values[5], a.m_Values[9] });
    const f32 sz = Length({ a.m_Values[2], a.m_Values[6], a.m_Values[10] });
    return std::fmax(sx, std::fmax(sy, sz));
}

// Determinant of the linear (3x3) part. Negative when the transform mirrors space, which turns the winding of every triangle
// around: glTF then asks for clockwise front faces.
inline f32 LinearDeterminant(const Affine& a)
{
    const f32* v = a.m_Values;
    return v[0] * (v[5] * v[10] - v[6] * v[9]) - v[1] * (v[4] * v[10] - v[6] * v[8]) + v[2] * (v[4] * v[9] - v[5] * v[8]);
}

// Translation * rotation about Y * uniform scale (enough for the preview and the stress scenes).
inline Affine MakeAffine(Vec3 position, f32 yaw, f32 scale)
{
    const f32 c = std::cos(yaw) * scale;
    const f32 s = std::sin(yaw) * scale;
    Affine a;
    a.m_Values[0] = c;
    a.m_Values[1] = 0.0f;
    a.m_Values[2] = s;
    a.m_Values[3] = position.m_X;
    a.m_Values[4] = 0.0f;
    a.m_Values[5] = scale;
    a.m_Values[6] = 0.0f;
    a.m_Values[7] = position.m_Y;
    a.m_Values[8] = -s;
    a.m_Values[9] = 0.0f;
    a.m_Values[10] = c;
    a.m_Values[11] = position.m_Z;
    return a;
}

inline Mat4 LookAt(Vec3 eye, Vec3 target, Vec3 up)
{
    const Vec3 f = Normalize(target - eye);
    const Vec3 s = Normalize(Cross(f, up));
    const Vec3 u = Cross(s, f);
    Mat4 m;
    const f32 v[16] = { s.m_X,  s.m_Y,  s.m_Z,  -Dot(s, eye), u.m_X, u.m_Y, u.m_Z, -Dot(u, eye),
                        -f.m_X, -f.m_Y, -f.m_Z, Dot(f, eye),  0,     0,     0,     1 };
    for (u32 i = 0; i < 16; ++i)
    {
        m.m_Values[i] = v[i];
    }
    return m;
}

// Right-handed perspective with clip depth 0 at the near plane and 1 at the far plane.
inline Mat4 Perspective(f32 fovYRadians, f32 aspect, f32 nearPlane, f32 farPlane)
{
    const f32 t = 1.0f / std::tan(fovYRadians * 0.5f);
    Mat4 m;
    const f32 range = nearPlane - farPlane;
    const f32 v[16] = { t / aspect, 0, 0,  0, 0, t, 0, 0, 0, 0, farPlane / range, nearPlane * farPlane / range,
                        0,          0, -1, 0 };
    for (u32 i = 0; i < 16; ++i)
    {
        m.m_Values[i] = v[i];
    }
    return m;
}

// Right-handed orthographic projection with clip depth 0 at the near plane and 1 at the far plane (the same depth
// convention as Perspective). The box is [left, right] x [bottom, top] x [-nearPlane, -farPlane] in view space.
inline Mat4 Orthographic(f32 left, f32 right, f32 bottom, f32 top, f32 nearPlane, f32 farPlane)
{
    const f32 width = right - left;
    const f32 height = top - bottom;
    const f32 depth = nearPlane - farPlane;
    Mat4 m;
    const f32 v[16] = { 2.0f / width, 0, 0, -(right + left) / width,
                        0, 2.0f / height, 0, -(top + bottom) / height,
                        0, 0, 1.0f / depth, nearPlane / depth,
                        0, 0, 0, 1 };
    for (u32 i = 0; i < 16; ++i)
    {
        m.m_Values[i] = v[i];
    }
    return m;
}

// `m` applied to the point (x, y, z, 1) and divided by w.
inline Vec3 ProjectPoint(const Mat4& m, Vec3 p)
{
    const f32* a = m.m_Values;
    const f32 x = a[0] * p.m_X + a[1] * p.m_Y + a[2] * p.m_Z + a[3];
    const f32 y = a[4] * p.m_X + a[5] * p.m_Y + a[6] * p.m_Z + a[7];
    const f32 z = a[8] * p.m_X + a[9] * p.m_Y + a[10] * p.m_Z + a[11];
    const f32 w = a[12] * p.m_X + a[13] * p.m_Y + a[14] * p.m_Z + a[15];
    const f32 inverseW = w != 0.0f ? 1.0f / w : 1.0f;
    return { x * inverseW, y * inverseW, z * inverseW };
}

// Six normalized planes (a, b, c, d), n.p + d >= 0 inside: left, right, bottom, top, near, far.
struct Frustum
{
    f32 m_Planes[6][4] = {};
};

inline Frustum ExtractFrustum(const Mat4& viewProjection)
{
    const f32* m = viewProjection.m_Values;
    Frustum out;
    for (u32 c = 0; c < 4; ++c)
    {
        out.m_Planes[0][c] = m[12 + c] + m[c];  // left   : w + x
        out.m_Planes[1][c] = m[12 + c] - m[c];  // right  : w - x
        out.m_Planes[2][c] = m[12 + c] + m[4 + c];  // bottom : w + y
        out.m_Planes[3][c] = m[12 + c] - m[4 + c];  // top    : w - y
        out.m_Planes[4][c] = m[8 + c];  // near   : z (depth 0..1)
        out.m_Planes[5][c] = m[12 + c] - m[8 + c];  // far    : w - z
    }
    for (u32 p = 0; p < 6; ++p)
    {
        f32* plane = out.m_Planes[p];
        const f32 length = std::sqrt(plane[0] * plane[0] + plane[1] * plane[1] + plane[2] * plane[2]);
        const f32 inverse = length > 0.0f ? 1.0f / length : 0.0f;
        for (u32 c = 0; c < 4; ++c)
        {
            plane[c] *= inverse;
        }
    }
    return out;
}

inline bool IsSphereInFrustum(const Frustum& frustum, const Sphere& s)
{
    for (u32 p = 0; p < 6; ++p)
    {
        const f32* plane = frustum.m_Planes[p];
        if (plane[0] * s.m_Center.m_X + plane[1] * s.m_Center.m_Y + plane[2] * s.m_Center.m_Z + plane[3] < -s.m_Radius)
        {
            return false;
        }
    }
    return true;
}

// ------------------------------------------------------------------------------------------------ scalar reference
// The plain C++ versions of everything below. They are the specification (the SIMD versions must match them, see
// engine/core/tests/SimdMathTests.cpp), the fallback on CPUs without a vector backend and the baseline of the benchmark.
namespace scalar
{
inline Mat4 Multiply(const Mat4& a, const Mat4& b)
{
    Mat4 out;
    for (u32 row = 0; row < 4; ++row)
    {
        for (u32 column = 0; column < 4; ++column)
        {
            f32 sum = 0.0f;
            for (u32 k = 0; k < 4; ++k)
            {
                sum += a.m_Values[row * 4 + k] * b.m_Values[k * 4 + column];
            }
            out.m_Values[row * 4 + column] = sum;
        }
    }
    return out;
}

inline Vec4 Multiply(const Mat4& m, Vec4 v)
{
    const f32* a = m.m_Values;
    return { a[0] * v.m_X + a[1] * v.m_Y + a[2] * v.m_Z + a[3] * v.m_W,
             a[4] * v.m_X + a[5] * v.m_Y + a[6] * v.m_Z + a[7] * v.m_W,
             a[8] * v.m_X + a[9] * v.m_Y + a[10] * v.m_Z + a[11] * v.m_W,
             a[12] * v.m_X + a[13] * v.m_Y + a[14] * v.m_Z + a[15] * v.m_W };
}

inline void TransformVec4s(const Mat4& m, const Vec4* in, u32 count, Vec4* out)
{
    for (u32 i = 0; i < count; ++i)
    {
        out[i] = Multiply(m, in[i]);
    }
}

inline Affine Compose(const Affine& outer, const Affine& inner)
{
    return ToAffine(Multiply(ToMat4(outer), ToMat4(inner)));
}

inline void TransformPoints(const Affine& a, const f32* x, const f32* y, const f32* z, u32 count, f32* outX, f32* outY,
                            f32* outZ)
{
    for (u32 i = 0; i < count; ++i)
    {
        const Vec3 p = TransformPoint(a, { x[i], y[i], z[i] });
        outX[i] = p.m_X;
        outY[i] = p.m_Y;
        outZ[i] = p.m_Z;
    }
}

inline Sphere TransformSphere(const Sphere& s, const Affine& a)
{
    return { TransformPoint(a, s.m_Center), s.m_Radius * MaxAxisScale(a) };
}

// The box that encloses the transformed box: centre transformed, half extents grown by the absolute linear part.
inline Aabb TransformAabb(const Affine& a, const Aabb& box)
{
    const Vec3 center = (box.m_Min + box.m_Max) * 0.5f;
    const Vec3 extent = (box.m_Max - box.m_Min) * 0.5f;
    const f32* m = a.m_Values;
    const Vec3 newCenter = TransformPoint(a, center);
    const Vec3 newExtent = { std::fabs(m[0]) * extent.m_X + std::fabs(m[1]) * extent.m_Y + std::fabs(m[2]) * extent.m_Z,
                             std::fabs(m[4]) * extent.m_X + std::fabs(m[5]) * extent.m_Y + std::fabs(m[6]) * extent.m_Z,
                             std::fabs(m[8]) * extent.m_X + std::fabs(m[9]) * extent.m_Y + std::fabs(m[10]) * extent.m_Z };
    return { newCenter - newExtent, newCenter + newExtent };
}

// Row indices (ascending) of the spheres that are inside all six planes and, when passMask is not null, whose mask has
// passBit. `outRows` needs room for `count` entries. Returns how many were written.
inline u32 CullSpheres(const Frustum& frustum, const f32* x, const f32* y, const f32* z, const f32* radius,
                       const u32* passMask, u32 passBit, u32 count, u32* outRows)
{
    u32 written = 0;
    for (u32 i = 0; i < count; ++i)
    {
        bool inside = passMask == nullptr || (passMask[i] & passBit) != 0;
        for (u32 p = 0; p < 6; ++p)
        {
            const f32* plane = frustum.m_Planes[p];
            inside &= (plane[0] * x[i] + plane[1] * y[i] + plane[2] * z[i] + plane[3] + radius[i]) >= 0.0f;
        }
        outRows[written] = i;
        written += inside ? 1u : 0u;
    }
    return written;
}
}  // namespace scalar

// ------------------------------------------------------------------------------------------------ SIMD versions
// Same results as core::scalar (bit-identical on x86 without FMA, within a few ULP of the dot-product magnitude elsewhere).
// With the scalar backend selected (Simd.h) they are the scalar code.
namespace detail
{
// Loads a 3x4 affine as three row vectors.
struct AffineRows
{
    simd::Float4 m_Row0;
    simd::Float4 m_Row1;
    simd::Float4 m_Row2;
};

inline AffineRows LoadAffineRows(const Affine& a)
{
    return { simd::Load(a.m_Values), simd::Load(a.m_Values + 4), simd::Load(a.m_Values + 8) };
}

// One output row of outer * inner: ((a0 * B0 + a1 * B1) + a2 * B2) + a3 * B3, with B0..B3 the rows of the inner matrix.
inline simd::Float4 CombineRow(const f32* outerRow, simd::Float4 b0, simd::Float4 b1, simd::Float4 b2, simd::Float4 b3)
{
    using namespace simd;
    return Add(Add(Add(Mul(Splat(outerRow[0]), b0), Mul(Splat(outerRow[1]), b1)), Mul(Splat(outerRow[2]), b2)),
               Mul(Splat(outerRow[3]), b3));
}
}  // namespace detail

inline Mat4 Multiply(const Mat4& a, const Mat4& b)
{
    if constexpr (simd::ACTIVE_LEVEL == simd::Level::SCALAR)
    {
        return scalar::Multiply(a, b);
    }
    else
    {
        const simd::Float4 b0 = simd::Load(b.m_Values);
        const simd::Float4 b1 = simd::Load(b.m_Values + 4);
        const simd::Float4 b2 = simd::Load(b.m_Values + 8);
        const simd::Float4 b3 = simd::Load(b.m_Values + 12);
        Mat4 out;
        for (u32 row = 0; row < 4; ++row)
        {
            simd::Store(out.m_Values + row * 4, detail::CombineRow(a.m_Values + row * 4, b0, b1, b2, b3));
        }
        return out;
    }
}

// One matrix times one vector stays plain code on purpose: with the matrix stored as rows, a vector version needs a 4x4
// transpose (eight shuffles) per call, and measured on SSE2 it was 1.9 times slower than this loop (1.68 ns against 0.88 ns,
// engine/core/BENCHMARKS.md), because the compiler overlaps the independent scalar products of neighbouring calls. For many
// vectors with one matrix use TransformVec4s below, which transposes once.
inline Vec4 Multiply(const Mat4& m, Vec4 v)
{
    return scalar::Multiply(m, v);
}

static_assert(sizeof(Vec4) == 4 * sizeof(f32), "TransformVec4s loads a Vec4 as one 4-wide vector");

// out[i] = m * in[i] for `count` vectors, same results as Multiply (the products are added in the same order). The matrix is
// transposed once; each vector is then c0 * x + c1 * y + c2 * z + c3 * w (a broadcast of each component, four multiplies, three
// adds). In place (out == in) is fine.
inline void TransformVec4s(const Mat4& m, const Vec4* in, u32 count, Vec4* out)
{
    if constexpr (simd::ACTIVE_LEVEL == simd::Level::SCALAR)
    {
        for (u32 i = 0; i < count; ++i)
        {
            out[i] = scalar::Multiply(m, in[i]);
        }
    }
    else
    {
        simd::Float4 c0 = simd::Load(m.m_Values);
        simd::Float4 c1 = simd::Load(m.m_Values + 4);
        simd::Float4 c2 = simd::Load(m.m_Values + 8);
        simd::Float4 c3 = simd::Load(m.m_Values + 12);
        simd::Transpose4x4(c0, c1, c2, c3);  // now c0 is column 0 of the matrix, and so on
        for (u32 i = 0; i < count; ++i)
        {
            const f32* v = &in[i].m_X;
            const simd::Float4 result = simd::Add(
                simd::Add(simd::Add(simd::Mul(c0, simd::Splat(v[0])), simd::Mul(c1, simd::Splat(v[1]))),
                          simd::Mul(c2, simd::Splat(v[2]))),
                simd::Mul(c3, simd::Splat(v[3])));
            simd::Store(&out[i].m_X, result);
        }
    }
}

// outer * inner for two affine transforms (the bottom row (0, 0, 0, 1) is implied).
inline Affine Compose(const Affine& outer, const Affine& inner)
{
    if constexpr (simd::ACTIVE_LEVEL == simd::Level::SCALAR)
    {
        return scalar::Compose(outer, inner);
    }
    else
    {
        const detail::AffineRows rows = detail::LoadAffineRows(inner);
        const simd::Float4 bottom = simd::Set(0.0f, 0.0f, 0.0f, 1.0f);
        Affine out;
        for (u32 row = 0; row < 3; ++row)
        {
            simd::Store(out.m_Values + row * 4,
                        detail::CombineRow(outer.m_Values + row * 4, rows.m_Row0, rows.m_Row1, rows.m_Row2, bottom));
        }
        return out;
    }
}

// out[i] = outer * inners[i]: scene transform propagation of one parent over its children. `out` may equal `inners`.
inline void ComposeAffines(const Affine& outer, const Affine* inners, u32 count, Affine* out)
{
    if constexpr (simd::ACTIVE_LEVEL == simd::Level::SCALAR)
    {
        for (u32 i = 0; i < count; ++i)
        {
            out[i] = scalar::Compose(outer, inners[i]);
        }
    }
    else
    {
        // The twelve outer elements are broadcast once; each child then costs three loads, twelve multiplies and three stores.
        simd::Float4 splat[12];
        for (u32 k = 0; k < 12; ++k)
        {
            splat[k] = simd::Splat(outer.m_Values[k]);
        }
        const simd::Float4 bottom = simd::Set(0.0f, 0.0f, 0.0f, 1.0f);
        for (u32 i = 0; i < count; ++i)
        {
            const detail::AffineRows rows = detail::LoadAffineRows(inners[i]);
            f32* result = out[i].m_Values;
            for (u32 row = 0; row < 3; ++row)
            {
                const simd::Float4* s = splat + row * 4;
                simd::Store(result + row * 4,
                            simd::Add(simd::Add(simd::Add(simd::Mul(s[0], rows.m_Row0), simd::Mul(s[1], rows.m_Row1)),
                                                simd::Mul(s[2], rows.m_Row2)),
                                      simd::Mul(s[3], bottom)));
            }
        }
    }
}

// `count` points given as separate x, y and z arrays (struct of arrays) -> transformed points. In place is fine.
inline void TransformPoints(const Affine& a, const f32* x, const f32* y, const f32* z, u32 count, f32* outX, f32* outY,
                            f32* outZ)
{
    u32 i = 0;
    if constexpr (simd::ACTIVE_LEVEL != simd::Level::SCALAR)
    {
        using namespace simd;
        const f32* m = a.m_Values;
        const Float4 m0 = Splat(m[0]), m1 = Splat(m[1]), m2 = Splat(m[2]), m3 = Splat(m[3]);
        const Float4 m4 = Splat(m[4]), m5 = Splat(m[5]), m6 = Splat(m[6]), m7 = Splat(m[7]);
        const Float4 m8 = Splat(m[8]), m9 = Splat(m[9]), m10 = Splat(m[10]), m11 = Splat(m[11]);
        for (; i + 4 <= count; i += 4)
        {
            const Float4 px = Load(x + i);
            const Float4 py = Load(y + i);
            const Float4 pz = Load(z + i);
            Store(outX + i, Add(Add(Add(Mul(m0, px), Mul(m1, py)), Mul(m2, pz)), m3));
            Store(outY + i, Add(Add(Add(Mul(m4, px), Mul(m5, py)), Mul(m6, pz)), m7));
            Store(outZ + i, Add(Add(Add(Mul(m8, px), Mul(m9, py)), Mul(m10, pz)), m11));
        }
    }
    scalar::TransformPoints(a, x + i, y + i, z + i, count - i, outX + i, outY + i, outZ + i);
}

// The same for an array of Vec3 (struct of arrays is faster: this gathers four points per step). In place is fine.
inline void TransformPoints(const Affine& a, const Vec3* points, u32 count, Vec3* out)
{
    u32 i = 0;
    if constexpr (simd::ACTIVE_LEVEL != simd::Level::SCALAR)
    {
        using namespace simd;
        const f32* m = a.m_Values;
        const Float4 m0 = Splat(m[0]), m1 = Splat(m[1]), m2 = Splat(m[2]), m3 = Splat(m[3]);
        const Float4 m4 = Splat(m[4]), m5 = Splat(m[5]), m6 = Splat(m[6]), m7 = Splat(m[7]);
        const Float4 m8 = Splat(m[8]), m9 = Splat(m[9]), m10 = Splat(m[10]), m11 = Splat(m[11]);
        for (; i + 4 <= count; i += 4)
        {
            const Vec3* p = points + i;
            const Float4 px = Set(p[0].m_X, p[1].m_X, p[2].m_X, p[3].m_X);
            const Float4 py = Set(p[0].m_Y, p[1].m_Y, p[2].m_Y, p[3].m_Y);
            const Float4 pz = Set(p[0].m_Z, p[1].m_Z, p[2].m_Z, p[3].m_Z);
            f32 resultX[4];
            f32 resultY[4];
            f32 resultZ[4];
            Store(resultX, Add(Add(Add(Mul(m0, px), Mul(m1, py)), Mul(m2, pz)), m3));
            Store(resultY, Add(Add(Add(Mul(m4, px), Mul(m5, py)), Mul(m6, pz)), m7));
            Store(resultZ, Add(Add(Add(Mul(m8, px), Mul(m9, py)), Mul(m10, pz)), m11));
            for (u32 lane = 0; lane < 4; ++lane)
            {
                out[i + lane] = { resultX[lane], resultY[lane], resultZ[lane] };
            }
        }
    }
    for (; i < count; ++i)
    {
        out[i] = TransformPoint(a, points[i]);
    }
}

inline Sphere TransformSphere(const Sphere& s, const Affine& a)
{
    if constexpr (simd::ACTIVE_LEVEL == simd::Level::SCALAR)
    {
        return scalar::TransformSphere(s, a);
    }
    else
    {
        using namespace simd;
        const detail::AffineRows rows = detail::LoadAffineRows(a);
        // Centre: lane i of the sum of the transposed products is ((r_i0 * x + r_i1 * y) + r_i2 * z) + r_i3.
        const Float4 point = Set(s.m_Center.m_X, s.m_Center.m_Y, s.m_Center.m_Z, 1.0f);
        Float4 p0 = Mul(rows.m_Row0, point);
        Float4 p1 = Mul(rows.m_Row1, point);
        Float4 p2 = Mul(rows.m_Row2, point);
        Float4 p3 = Zero();
        Transpose4x4(p0, p1, p2, p3);
        f32 center[4];
        Store(center, Add(Add(Add(p0, p1), p2), p3));
        // Scale: lane c of (r0 * r0 + r1 * r1) + r2 * r2 is the squared length of column c of the linear part.
        f32 lengths[4];
        Store(lengths, Sqrt(Add(Add(Mul(rows.m_Row0, rows.m_Row0), Mul(rows.m_Row1, rows.m_Row1)),
                                Mul(rows.m_Row2, rows.m_Row2))));
        const f32 scale = std::fmax(lengths[0], std::fmax(lengths[1], lengths[2]));
        return { { center[0], center[1], center[2] }, s.m_Radius * scale };
    }
}

// out[i] = TransformSphere(locals[i], transforms[i]): the batch form used when many instance bounds change together.
inline void TransformSpheres(const Sphere* locals, const Affine* transforms, u32 count, Sphere* out)
{
    for (u32 i = 0; i < count; ++i)
    {
        out[i] = TransformSphere(locals[i], transforms[i]);
    }
}

inline Aabb TransformAabb(const Affine& a, const Aabb& box)
{
    if constexpr (simd::ACTIVE_LEVEL == simd::Level::SCALAR)
    {
        return scalar::TransformAabb(a, box);
    }
    else
    {
        using namespace simd;
        // Columns of the 3x4 matrix: c0..c2 the linear part, c3 the translation (lane 3 is zero).
        Float4 c0 = Load(a.m_Values);
        Float4 c1 = Load(a.m_Values + 4);
        Float4 c2 = Load(a.m_Values + 8);
        Float4 c3 = Zero();
        Transpose4x4(c0, c1, c2, c3);
        const Vec3 center = (box.m_Min + box.m_Max) * 0.5f;
        const Vec3 extent = (box.m_Max - box.m_Min) * 0.5f;
        const Float4 newCenter =
            Add(Add(Add(Mul(c0, Splat(center.m_X)), Mul(c1, Splat(center.m_Y))), Mul(c2, Splat(center.m_Z))), c3);
        const Float4 newExtent =
            Add(Add(Mul(Abs(c0), Splat(extent.m_X)), Mul(Abs(c1), Splat(extent.m_Y))), Mul(Abs(c2), Splat(extent.m_Z)));
        f32 low[4];
        f32 high[4];
        Store(low, Sub(newCenter, newExtent));
        Store(high, Add(newCenter, newExtent));
        return { { low[0], low[1], low[2] }, { high[0], high[1], high[2] } };
    }
}

// Frustum culling of `count` spheres given as separate x, y, z and radius arrays. Writes the ascending indices of the
// visible ones to `outRows` (room for `count` entries: slot `written` is overwritten for every rejected sphere) and returns how many.
// `passMask` (may be null) keeps only entries whose mask has `passBit`.
inline u32 CullSpheres(const Frustum& frustum, const f32* x, const f32* y, const f32* z, const f32* radius,
                       const u32* passMask, u32 passBit, u32 count, u32* outRows)
{
    u32 i = 0;
    u32 written = 0;
    if constexpr (simd::ACTIVE_LEVEL != simd::Level::SCALAR)
    {
        // Appends the rows of one block whose bit is set (and whose pass mask matches); branch-free like the scalar loop.
        const auto append = [&](u32 bits, u32 first, u32 lanes)
        {
            for (u32 lane = 0; lane < lanes; ++lane)
            {
                u32 keep = (bits >> lane) & 1u;
                if (passMask != nullptr)
                {
                    keep &= (passMask[first + lane] & passBit) != 0 ? 1u : 0u;
                }
                outRows[written] = first + lane;
                written += keep;
            }
        };
#ifdef PRISMLAB_SIMD_HAS_AVX
        for (; i + 8 <= count; i += 8)
        {
            const __m256 px = _mm256_loadu_ps(x + i);
            const __m256 py = _mm256_loadu_ps(y + i);
            const __m256 pz = _mm256_loadu_ps(z + i);
            const __m256 pr = _mm256_loadu_ps(radius + i);
            __m256 inside = _mm256_castsi256_ps(_mm256_set1_epi32(-1));
            for (u32 p = 0; p < 6; ++p)
            {
                const f32* plane = frustum.m_Planes[p];
                __m256 distance = _mm256_add_ps(_mm256_mul_ps(_mm256_set1_ps(plane[0]), px),
                                                _mm256_mul_ps(_mm256_set1_ps(plane[1]), py));
                distance = _mm256_add_ps(distance, _mm256_mul_ps(_mm256_set1_ps(plane[2]), pz));
                distance = _mm256_add_ps(_mm256_add_ps(distance, _mm256_set1_ps(plane[3])), pr);
                inside = _mm256_and_ps(inside, _mm256_cmp_ps(distance, _mm256_setzero_ps(), _CMP_GE_OQ));
            }
            append(static_cast<u32>(_mm256_movemask_ps(inside)), i, 8);
        }
#endif
        for (; i + 4 <= count; i += 4)
        {
            using namespace simd;
            const Float4 px = Load(x + i);
            const Float4 py = Load(y + i);
            const Float4 pz = Load(z + i);
            const Float4 pr = Load(radius + i);
            Float4 inside = GreaterEqual(Splat(1.0f), Zero());  // all lanes true
            for (u32 p = 0; p < 6; ++p)
            {
                const f32* plane = frustum.m_Planes[p];
                Float4 distance = Add(Mul(Splat(plane[0]), px), Mul(Splat(plane[1]), py));
                distance = Add(distance, Mul(Splat(plane[2]), pz));
                distance = Add(Add(distance, Splat(plane[3])), pr);
                inside = And(inside, GreaterEqual(distance, Zero()));
            }
            append(MoveMask(inside), i, 4);
        }
    }
    // The tail (and the whole range on the scalar backend) uses the reference formula, continuing at index i.
    for (; i < count; ++i)
    {
        bool inside = passMask == nullptr || (passMask[i] & passBit) != 0;
        for (u32 p = 0; p < 6; ++p)
        {
            const f32* plane = frustum.m_Planes[p];
            inside &= (plane[0] * x[i] + plane[1] * y[i] + plane[2] * z[i] + plane[3] + radius[i]) >= 0.0f;
        }
        outRows[written] = i;
        written += inside ? 1u : 0u;
    }
    return written;
}

// ------------------------------------------------------------------------------------------------ transpose, inverse, rotations
namespace scalar
{
inline Mat4 Transpose(const Mat4& m)
{
    Mat4 out;
    for (u32 row = 0; row < 4; ++row)
    {
        for (u32 column = 0; column < 4; ++column)
        {
            out.m_Values[column * 4 + row] = m.m_Values[row * 4 + column];
        }
    }
    return out;
}
}  // namespace scalar

inline Mat4 Transpose(const Mat4& m)
{
    if constexpr (simd::ACTIVE_LEVEL == simd::Level::SCALAR)
    {
        return scalar::Transpose(m);
    }
    else
    {
        simd::Float4 r0 = simd::Load(m.m_Values);
        simd::Float4 r1 = simd::Load(m.m_Values + 4);
        simd::Float4 r2 = simd::Load(m.m_Values + 8);
        simd::Float4 r3 = simd::Load(m.m_Values + 12);
        simd::Transpose4x4(r0, r1, r2, r3);
        Mat4 out;
        simd::Store(out.m_Values, r0);
        simd::Store(out.m_Values + 4, r1);
        simd::Store(out.m_Values + 8, r2);
        simd::Store(out.m_Values + 12, r3);
        return out;
    }
}

// Pivots smaller than this (in the double precision elimination) make Inverse report a singular matrix.
constexpr f64 INVERSE_PIVOT_EPSILON = 1e-12;

// General 4x4 inverse by Gauss-Jordan elimination with partial pivoting, computed in double precision. Returns false and
// leaves `out` untouched when the matrix is singular (or has a non-finite element). Scalar code: it runs once per camera or
// per edited object, not per instance.
inline bool Inverse(const Mat4& m, Mat4& out)
{
    f64 work[4][8];
    for (u32 row = 0; row < 4; ++row)
    {
        for (u32 column = 0; column < 4; ++column)
        {
            work[row][column] = static_cast<f64>(m.m_Values[row * 4 + column]);
            work[row][4 + column] = row == column ? 1.0 : 0.0;
        }
    }
    for (u32 column = 0; column < 4; ++column)
    {
        u32 pivotRow = column;
        for (u32 row = column + 1; row < 4; ++row)
        {
            if (std::fabs(work[row][column]) > std::fabs(work[pivotRow][column]))
            {
                pivotRow = row;
            }
        }
        const f64 pivot = work[pivotRow][column];
        if (!(std::fabs(pivot) >= INVERSE_PIVOT_EPSILON))  // also true for NaN
        {
            return false;
        }
        for (u32 k = 0; k < 8; ++k)
        {
            const f64 swapped = work[column][k];
            work[column][k] = work[pivotRow][k];
            work[pivotRow][k] = swapped;
        }
        const f64 inversePivot = 1.0 / pivot;
        for (u32 k = 0; k < 8; ++k)
        {
            work[column][k] *= inversePivot;
        }
        for (u32 row = 0; row < 4; ++row)
        {
            if (row == column)
            {
                continue;
            }
            const f64 factor = work[row][column];
            for (u32 k = 0; k < 8; ++k)
            {
                work[row][k] -= factor * work[column][k];
            }
        }
    }
    for (u32 row = 0; row < 4; ++row)
    {
        for (u32 column = 0; column < 4; ++column)
        {
            out.m_Values[row * 4 + column] = static_cast<f32>(work[row][4 + column]);
        }
    }
    return true;
}

// Unit quaternion (x, y, z) * sin(angle / 2), w = cos(angle / 2): a rotation by `angle` about the axis (right-handed).
struct Quat
{
    f32 m_X = 0.0f;
    f32 m_Y = 0.0f;
    f32 m_Z = 0.0f;
    f32 m_W = 1.0f;
};

// `axis` must be normalized.
inline Quat QuatFromAxisAngle(Vec3 axis, f32 angleRadians)
{
    const f32 half = angleRadians * 0.5f;
    const f32 s = std::sin(half);
    return { axis.m_X * s, axis.m_Y * s, axis.m_Z * s, std::cos(half) };
}

// Rotation matrix (column vectors: p' = R * p) of a unit quaternion.
inline Mat4 QuatToMat4(Quat q)
{
    const f32 xx = q.m_X * q.m_X;
    const f32 yy = q.m_Y * q.m_Y;
    const f32 zz = q.m_Z * q.m_Z;
    const f32 xy = q.m_X * q.m_Y;
    const f32 xz = q.m_X * q.m_Z;
    const f32 yz = q.m_Y * q.m_Z;
    const f32 xw = q.m_X * q.m_W;
    const f32 yw = q.m_Y * q.m_W;
    const f32 zw = q.m_Z * q.m_W;
    Mat4 m;
    const f32 v[16] = { 1.0f - 2.0f * (yy + zz), 2.0f * (xy - zw), 2.0f * (xz + yw), 0.0f,
                        2.0f * (xy + zw), 1.0f - 2.0f * (xx + zz), 2.0f * (yz - xw), 0.0f,
                        2.0f * (xz - yw), 2.0f * (yz + xw), 1.0f - 2.0f * (xx + yy), 0.0f,
                        0.0f, 0.0f, 0.0f, 1.0f };
    for (u32 i = 0; i < 16; ++i)
    {
        m.m_Values[i] = v[i];
    }
    return m;
}

// The unit quaternion of the rotation in the upper 3x3 of `m` (which must be a pure rotation). The sign is not fixed: q and
// -q are the same rotation. Branches on the largest diagonal term so the square root never sees a value near zero.
inline Quat Mat4ToQuat(const Mat4& m)
{
    const f32* a = m.m_Values;
    const f32 trace = a[0] + a[5] + a[10];
    Quat q;
    if (trace > 0.0f)
    {
        const f32 s = std::sqrt(trace + 1.0f) * 2.0f;
        q = { (a[9] - a[6]) / s, (a[2] - a[8]) / s, (a[4] - a[1]) / s, 0.25f * s };
    }
    else if (a[0] > a[5] && a[0] > a[10])
    {
        const f32 s = std::sqrt(1.0f + a[0] - a[5] - a[10]) * 2.0f;
        q = { 0.25f * s, (a[1] + a[4]) / s, (a[2] + a[8]) / s, (a[9] - a[6]) / s };
    }
    else if (a[5] > a[10])
    {
        const f32 s = std::sqrt(1.0f + a[5] - a[0] - a[10]) * 2.0f;
        q = { (a[1] + a[4]) / s, 0.25f * s, (a[6] + a[9]) / s, (a[2] - a[8]) / s };
    }
    else
    {
        const f32 s = std::sqrt(1.0f + a[10] - a[0] - a[5]) * 2.0f;
        q = { (a[2] + a[8]) / s, (a[6] + a[9]) / s, 0.25f * s, (a[4] - a[1]) / s };
    }
    return q;
}
}  // namespace core
