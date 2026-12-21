// Source/Scene/Transform.h
// The local transform of a scene node (translation, rotation quaternion, scale) and the two operations propagation needs:
// local matrix and affine multiply. Plain data, reflected (the inspector shows it, the scene file stores it). The matrix type
// is core::Affine from Source/Core Math.h; the TRS helpers live here until Math.h grows a quaternion.

#pragma once

#include <cmath>

#include "Core/BasicTypes.h"
#include "Core/Math.h"
#include "Reflect/MetaTags.h"

namespace scene
{
	// Local transform relative to the parent: scale first, then rotation, then translation. Arrays (not core::Vec3) so metagen can
	// reflect them; PositionOf() / ScaleOf() below give the core::Vec3 view.
	META_STRUCT(inspect)

	struct LocalTransformComponent
	{
		META_PROPERTY(ui.drag, step = 0.01f, tooltip = "Translation relative to the parent")
		f32 m_Position[3] = { 0.0f, 0.0f, 0.0f };

		META_PROPERTY(tooltip = "Unit quaternion x y z w")
		f32 m_Rotation[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

		META_PROPERTY(ui.drag, step = 0.01f, tooltip = "Scale along the local axes")
		f32 m_Scale[3] = { 1.0f, 1.0f, 1.0f };
	};

	inline core::Vec3 PositionOf(const LocalTransformComponent& local)
	{
		return { local.m_Position[0], local.m_Position[1], local.m_Position[2] };
	}

	inline core::Vec3 ScaleOf(const LocalTransformComponent& local)
	{
		return { local.m_Scale[0], local.m_Scale[1], local.m_Scale[2] };
	}

	// Rotation of `radians` about a unit axis, as x y z w.
	inline void QuaternionFromAxisAngle(core::Vec3 axis, f32 radians, f32 (&out)[4])
	{
		const f32 half = radians * 0.5f;
		const f32 s = std::sin(half);
		out[0] = axis.x * s;
		out[1] = axis.y * s;
		out[2] = axis.z * s;
		out[3] = std::cos(half);
	}

	// A rotation whose squared length differs from 1 by no more than this is kept as it is.
	inline constexpr f32 ROTATION_LENGTH_TOLERANCE = 1.0e-4f;

	inline f32 RotationLengthSquared(const f32 (&rotation)[4])
	{
		return rotation[0] * rotation[0] + rotation[1] * rotation[1] + rotation[2] * rotation[2] + rotation[3] * rotation[3];
	}

	// False for a quaternion with a part that is not finite, or so large that its squared length is not.
	inline bool IsFiniteRotation(const f32 (&rotation)[4])
	{
		return std::isfinite(RotationLengthSquared(rotation));
	}

	inline bool IsFiniteLocal(const LocalTransformComponent& local)
	{
		for (f32 value : local.m_Position)
		{
			if (!std::isfinite(value))
			{
				return false;
			}
		}

		for (f32 value : local.m_Scale)
		{
			if (!std::isfinite(value))
			{
				return false;
			}
		}

		return IsFiniteRotation(local.m_Rotation);
	}

	// False for a zero quaternion and for one that is not finite.
	inline bool IsUsableRotation(const f32 (&rotation)[4])
	{
		const bool isFinite = IsFiniteRotation(rotation);

		if (!isFinite)
		{
			return false;
		}

		const f32 lengthSquared = RotationLengthSquared(rotation);

		return lengthSquared > 0.0f;
	}

	// For rotations that come from a file: one off unit length is scaled back to it, and one that is no rotation becomes
	// the identity. LocalMatrix does not do this, so propagation pays nothing for it.
	inline void RepairRotation(f32 (&rotation)[4])
	{
		if (!IsUsableRotation(rotation))
		{
			rotation[0] = 0.0f;
			rotation[1] = 0.0f;
			rotation[2] = 0.0f;
			rotation[3] = 1.0f;

			return;
		}

		const f32 lengthSquared = RotationLengthSquared(rotation);

		if (std::fabs(lengthSquared - 1.0f) > ROTATION_LENGTH_TOLERANCE)
		{
			const f32 inverseLength = 1.0f / std::sqrt(lengthSquared);

			for (f32& part : rotation)
			{
				part *= inverseLength;
			}
		}
	}

	// The 3x4 matrix of a local transform (core::Affine layout: m_Values[row * 4 + column], column 3 = translation).
	inline core::Affine LocalMatrix(const LocalTransformComponent& local)
	{
		const f32 x = local.m_Rotation[0];
		const f32 y = local.m_Rotation[1];
		const f32 z = local.m_Rotation[2];
		const f32 w = local.m_Rotation[3];
		const f32 xx = x * x;
		const f32 yy = y * y;
		const f32 zz = z * z;
		const f32 xy = x * y;
		const f32 xz = x * z;
		const f32 yz = y * z;
		const f32 wx = w * x;
		const f32 wy = w * y;
		const f32 wz = w * z;
		const f32 sx = local.m_Scale[0];
		const f32 sy = local.m_Scale[1];
		const f32 sz = local.m_Scale[2];
		core::Affine m;
		f32* v = m.m_Values;
		v[0] = (1.0f - 2.0f * (yy + zz)) * sx;
		v[1] = (2.0f * (xy - wz)) * sy;
		v[2] = (2.0f * (xz + wy)) * sz;
		v[3] = local.m_Position[0];
		v[4] = (2.0f * (xy + wz)) * sx;
		v[5] = (1.0f - 2.0f * (xx + zz)) * sy;
		v[6] = (2.0f * (yz - wx)) * sz;
		v[7] = local.m_Position[1];
		v[8] = (2.0f * (xz - wy)) * sx;
		v[9] = (2.0f * (yz + wx)) * sy;
		v[10] = (1.0f - 2.0f * (xx + yy)) * sz;
		v[11] = local.m_Position[2];

		return m;
	}

	// One entry of a * b (see MultiplyAffine): row `row`, column `column`.
	inline f32 MultiplyAffineEntry(const core::Affine& a, const core::Affine& b, u32 row, u32 column)
	{
		const f32* r = a.m_Values + row * 4;
		f32 sum = r[0] * b.m_Values[column] + r[1] * b.m_Values[4 + column] + r[2] * b.m_Values[8 + column];

		if (column == 3)
		{
			sum += r[3];
		}

		return sum;
	}

	// a * b for affine transforms (the implicit fourth row is 0 0 0 1): world = parentWorld * local. The operation order is fixed so
	// the job, the serial path and the test reference produce the same bits.
	inline core::Affine MultiplyAffine(const core::Affine& a, const core::Affine& b)
	{
		core::Affine out;

		for (u32 row = 0; row < 3; ++row)
		{
			for (u32 column = 0; column < 4; ++column)
			{
				out.m_Values[row * 4 + column] = MultiplyAffineEntry(a, b, row, column);
			}
		}

		return out;
	}
} // namespace scene
