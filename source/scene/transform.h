// source/scene/transform.h
// Local TRS transform, quaternion helpers and the affine compose used by propagation and by the reference tests.
#pragma once

#include <cmath>

#include <render/vecmath.h>

namespace scene
{
// Unit quaternion (x, y, z, w); identity by default.
struct Quat
{
    f32 m_X = 0.0f;
    f32 m_Y = 0.0f;
    f32 m_Z = 0.0f;
    f32 m_W = 1.0f;
};

// Local transform relative to the parent: translation, rotation, scale (applied scale first, then rotation, then
// translation). Kept as TRS (not a matrix) because the editor edits these three values.
struct Transform
{
    render::Vec3 m_Position;
    Quat m_Rotation;
    render::Vec3 m_Scale = { 1.0f, 1.0f, 1.0f };
};

// Rotation of `radians` about a unit axis.
inline Quat QuatFromAxisAngle(render::Vec3 axis, f32 radians)
{
    const f32 half = radians * 0.5f;
    const f32 s = std::sin(half);
    return { axis.m_X * s, axis.m_Y * s, axis.m_Z * s, std::cos(half) };
}

// The 3x4 matrix of a TRS transform (render::Affine layout: m_V[row * 4 + column], column 3 = translation).
inline render::Affine LocalMatrix(const Transform& t)
{
    const Quat& q = t.m_Rotation;
    const f32 xx = q.m_X * q.m_X;
    const f32 yy = q.m_Y * q.m_Y;
    const f32 zz = q.m_Z * q.m_Z;
    const f32 xy = q.m_X * q.m_Y;
    const f32 xz = q.m_X * q.m_Z;
    const f32 yz = q.m_Y * q.m_Z;
    const f32 wx = q.m_W * q.m_X;
    const f32 wy = q.m_W * q.m_Y;
    const f32 wz = q.m_W * q.m_Z;
    const f32 sx = t.m_Scale.m_X;
    const f32 sy = t.m_Scale.m_Y;
    const f32 sz = t.m_Scale.m_Z;
    render::Affine m;
    m.m_V[0] = (1.0f - 2.0f * (yy + zz)) * sx;
    m.m_V[1] = (2.0f * (xy - wz)) * sy;
    m.m_V[2] = (2.0f * (xz + wy)) * sz;
    m.m_V[3] = t.m_Position.m_X;
    m.m_V[4] = (2.0f * (xy + wz)) * sx;
    m.m_V[5] = (1.0f - 2.0f * (xx + zz)) * sy;
    m.m_V[6] = (2.0f * (yz - wx)) * sz;
    m.m_V[7] = t.m_Position.m_Y;
    m.m_V[8] = (2.0f * (xz - wy)) * sx;
    m.m_V[9] = (2.0f * (yz + wx)) * sy;
    m.m_V[10] = (1.0f - 2.0f * (xx + yy)) * sz;
    m.m_V[11] = t.m_Position.m_Z;
    return m;
}

// a * b for affine transforms (the implicit fourth row is 0 0 0 1): world = parentWorld * local.
// Written out with a fixed operation order so every caller (systems, reference, extraction test) gets the same bits.
inline render::Affine MultiplyAffine(const render::Affine& a, const render::Affine& b)
{
    constexpr u32 ROWS = 3;
    constexpr u32 COLUMNS = 4;
    constexpr u32 TRANSLATION = 3;
    render::Affine out;
    for (u32 row = 0; row < ROWS; ++row)
    {
        const f32* r = a.m_V + row * COLUMNS;
        for (u32 column = 0; column < COLUMNS; ++column)
        {
            f32 sum = r[0] * b.m_V[column] + r[1] * b.m_V[COLUMNS + column] + r[2] * b.m_V[2 * COLUMNS + column];
            if (column == TRANSLATION)
            {
                sum += r[TRANSLATION];
            }
            out.m_V[row * COLUMNS + column] = sum;
        }
    }
    return out;
}
}  // namespace scene
