// engine/core/include/core/Math.h
// Vector, matrix and frustum math. Column-vector convention (clip = M * p), matrices stored as rows (row-major,
// m_Values[row * 4 + column]), right-handed view space looking down -Z, clip depth 0..1 (the SDL GPU / D3D convention).
#pragma once

#include <cmath>

#include <core/BasicTypes.h>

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

inline Sphere TransformSphere(const Sphere& s, const Affine& a)
{
    return { TransformPoint(a, s.m_Center), s.m_Radius * MaxAxisScale(a) };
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
}  // namespace core
