// Source/Core/Math.h
// Vector, matrix and frustum math. Column-vector convention (clip = M * p), matrices stored as rows (row-major,
// m_Values[row * 4 + column]), right-handed view space looking down -Z, clip depth 0..1 (the SDL GPU / D3D convention).

#pragma once

#include <cmath>

#include "Core/BasicTypes.h"
#include "Core/SIMD.h"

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
		f32 x = 0.0f;
		f32 y = 0.0f;
		f32 z = 0.0f;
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
		f32 x = 0.0f;
		f32 y = 0.0f;
		f32 z = 0.0f;
		f32 w = 0.0f;
	};

	// Axis-aligned box by its two corners.
	struct Aabb
	{
		Vec3 m_Min;
		Vec3 m_Max;
	};

	inline constexpr f32 PI = 3.14159265358979f;

	inline Vec3 operator+(Vec3 a, Vec3 b)
	{
		return { a.x + b.x, a.y + b.y, a.z + b.z };
	}

	inline Vec3 operator-(Vec3 a, Vec3 b)
	{
		return { a.x - b.x, a.y - b.y, a.z - b.z };
	}

	inline Vec3 operator*(Vec3 a, f32 s)
	{
		return { a.x * s, a.y * s, a.z * s };
	}

	inline f32 Dot(Vec3 a, Vec3 b)
	{
		return a.x * b.x + a.y * b.y + a.z * b.z;
	}

	inline f32 Length(Vec3 a)
	{
		return std::sqrt(Dot(a, a));
	}

	inline Vec3 Cross(Vec3 a, Vec3 b)
	{
		return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
	}

	// Returns zero when the computed length is zero or NaN.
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

	// Discards the last row; projective components there are not preserved.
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
		return
		{
			a.m_Values[0] * p.x + a.m_Values[1] * p.y + a.m_Values[2] * p.z + a.m_Values[3],
			a.m_Values[4] * p.x + a.m_Values[5] * p.y + a.m_Values[6] * p.z + a.m_Values[7],
			a.m_Values[8] * p.x + a.m_Values[9] * p.y + a.m_Values[10] * p.z + a.m_Values[11],
		};
	}

	// The factor a bounding sphere radius grows by: never less than the most the linear part lengthens any direction.
	// With perpendicular axes (rotation and scale) it is the largest axis scale; under shear the longest axis is too small,
	// so it takes the largest row sum of |column i . column j|, which bounds the square of that stretch (Gershgorin).
	inline f32 MaxAxisScale(const Affine& a)
	{
		const Vec3 x = { a.m_Values[0], a.m_Values[4], a.m_Values[8] };
		const Vec3 y = { a.m_Values[1], a.m_Values[5], a.m_Values[9] };
		const Vec3 z = { a.m_Values[2], a.m_Values[6], a.m_Values[10] };
		const f32 xy = std::fabs(Dot(x, y));
		const f32 xz = std::fabs(Dot(x, z));
		const f32 yz = std::fabs(Dot(y, z));
		const f32 boundX = Dot(x, x) + xy + xz;
		const f32 boundY = xy + Dot(y, y) + yz;
		const f32 boundZ = xz + yz + Dot(z, z);

		return std::sqrt(std::fmax(boundX, std::fmax(boundY, boundZ)));
	}

	// Determinant of the linear (3x3) part. Negative when the transform mirrors space, which turns the winding of every triangle
	// around: glTF then asks for clockwise front faces.
	inline f32 LinearDeterminant(const Affine& a)
	{
		const f32* v = a.m_Values;

		return v[0] * (v[5] * v[10] - v[6] * v[9]) - v[1] * (v[4] * v[10] - v[6] * v[8]) +
			v[2] * (v[4] * v[9] - v[5] * v[8]);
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
		a.m_Values[3] = position.x;
		a.m_Values[4] = 0.0f;
		a.m_Values[5] = scale;
		a.m_Values[6] = 0.0f;
		a.m_Values[7] = position.y;
		a.m_Values[8] = -s;
		a.m_Values[9] = 0.0f;
		a.m_Values[10] = c;
		a.m_Values[11] = position.z;

		return a;
	}

	// Coincident eye and target, or a parallel up vector, produces a degenerate basis.
	inline Mat4 LookAt(Vec3 eye, Vec3 target, Vec3 up)
	{
		const Vec3 f = Normalize(target - eye);
		const Vec3 s = Normalize(Cross(f, up));
		const Vec3 u = Cross(s, f);
		Mat4 m;
		const f32 v[16] =
		{
			s.x,
			s.y,
			s.z,
			-Dot(s, eye),
			u.x,
			u.y,
			u.z,
			-Dot(u, eye),
			-f.x,
			-f.y,
			-f.z,
			Dot(f, eye),
			0,
			0,
			0,
			1,
		};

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
		const f32 v[16] =
		{
			t / aspect,
			0,
			0,
			0,
			0,
			t,
			0,
			0,
			0,
			0,
			farPlane / range,
			nearPlane * farPlane / range,
			0,
			0,
			-1,
			0,
		};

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
		const f32 v[16] =
		{
			2.0f / width,
			0,
			0,
			-(right + left) / width,
			0,
			2.0f / height,
			0,
			-(top + bottom) / height,
			0,
			0,
			1.0f / depth,
			nearPlane / depth,
			0,
			0,
			0,
			1,
		};

		for (u32 i = 0; i < 16; ++i)
		{
			m.m_Values[i] = v[i];
		}

		return m;
	}

	// Applies `m` to (x, y, z, 1) and divides by w; when w is zero, returns the undivided coordinates.
	inline Vec3 ProjectPoint(const Mat4& m, Vec3 p)
	{
		const f32* a = m.m_Values;
		const f32 x = a[0] * p.x + a[1] * p.y + a[2] * p.z + a[3];
		const f32 y = a[4] * p.x + a[5] * p.y + a[6] * p.z + a[7];
		const f32 z = a[8] * p.x + a[9] * p.y + a[10] * p.z + a[11];
		const f32 w = a[12] * p.x + a[13] * p.y + a[14] * p.z + a[15];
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
			out.m_Planes[0][c] = m[12 + c] + m[c]; // left   : w + x
			out.m_Planes[1][c] = m[12 + c] - m[c]; // right  : w - x
			out.m_Planes[2][c] = m[12 + c] + m[4 + c]; // bottom : w + y
			out.m_Planes[3][c] = m[12 + c] - m[4 + c]; // top    : w - y
			out.m_Planes[4][c] = m[8 + c]; // near   : z (depth 0..1)
			out.m_Planes[5][c] = m[12 + c] - m[8 + c]; // far    : w - z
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

	// A sphere touching a plane is considered inside.
	inline bool IsSphereInFrustum(const Frustum& frustum, const Sphere& s)
	{
		for (u32 p = 0; p < 6; ++p)
		{
			const f32* plane = frustum.m_Planes[p];

			if (plane[0] * s.m_Center.x + plane[1] * s.m_Center.y + plane[2] * s.m_Center.z + plane[3] < -s.m_Radius)
			{
				return false;
			}
		}

		return true;
	}

	// ------------------------------------------------------------------------------------------------ scalar reference
	// The plain C++ versions of everything below. They are the specification (the SIMD versions must match them, see
	// Source/Core/Tests/SIMDMathTests.cpp), the fallback on CPUs without a vector backend and the baseline of the benchmark.
	namespace scalar
	{
		// One element of a * b: the dot product of row `row` of `a` with column `column` of `b`.
		inline f32 MultiplyElement(const Mat4& a, const Mat4& b, u32 row, u32 column)
		{
			f32 sum = 0.0f;

			for (u32 k = 0; k < 4; ++k)
			{
				sum += a.m_Values[row * 4 + k] * b.m_Values[k * 4 + column];
			}

			return sum;
		}

		inline Mat4 Multiply(const Mat4& a, const Mat4& b)
		{
			Mat4 out;

			for (u32 row = 0; row < 4; ++row)
			{
				for (u32 column = 0; column < 4; ++column)
				{
					out.m_Values[row * 4 + column] = MultiplyElement(a, b, row, column);
				}
			}

			return out;
		}

		inline Vec4 Multiply(const Mat4& m, Vec4 v)
		{
			const f32* a = m.m_Values;

			return
			{
				a[0] * v.x + a[1] * v.y + a[2] * v.z + a[3] * v.w,
				a[4] * v.x + a[5] * v.y + a[6] * v.z + a[7] * v.w,
				a[8] * v.x + a[9] * v.y + a[10] * v.z + a[11] * v.w,
				a[12] * v.x + a[13] * v.y + a[14] * v.z + a[15] * v.w,
			};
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

		inline void TransformPoints(
			const Affine& a,
			const f32* x,
			const f32* y,
			const f32* z,
			u32 count,
			f32* outX,
			f32* outY,
			f32* outZ
		)
		{
			for (u32 i = 0; i < count; ++i)
			{
				const Vec3 p = TransformPoint(a, { x[i], y[i], z[i] });
				outX[i] = p.x;
				outY[i] = p.y;
				outZ[i] = p.z;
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
			const Vec3 newExtent =
			{
				std::fabs(m[0]) * extent.x + std::fabs(m[1]) * extent.y + std::fabs(m[2]) * extent.z,
				std::fabs(m[4]) * extent.x + std::fabs(m[5]) * extent.y + std::fabs(m[6]) * extent.z,
				std::fabs(m[8]) * extent.x + std::fabs(m[9]) * extent.y + std::fabs(m[10]) * extent.z,
			};

			return { newCenter - newExtent, newCenter + newExtent };
		}

		// Row indices (ascending) of the spheres that are inside all six planes and, when passMask is not null, whose mask has
		// passBit. `outRows` needs room for `count` entries. Returns how many were written.
		inline u32 CullSpheres(
			const Frustum& frustum,
			const f32* x,
			const f32* y,
			const f32* z,
			const f32* radius,
			const u32* passMask,
			u32 passBit,
			u32 count,
			u32* outRows
		)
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
	} // namespace scalar

	// ------------------------------------------------------------------------------------------------ SIMD versions
	// Same results as core::scalar (bit-identical on x86 without FMA, within a few ULP of the dot-product magnitude elsewhere).
	// With the scalar backend selected (SIMD.h) they are the scalar code.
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
			return { simd::Load(a.m_Values),
				simd::Load(a.m_Values + 4),
				simd::Load(a.m_Values + 8) };
		}

		// One output row of outer * inner: ((a0 * B0 + a1 * B1) + a2 * B2) + a3 * B3, with B0..B3 the rows of the inner matrix.
		inline simd::Float4 CombineRow(const f32* outerRow, simd::Float4 b0, simd::Float4 b1, simd::Float4 b2, simd::Float4 b3)
		{
			return simd::Add
			(
				simd::Add
				(
					simd::Add(simd::Mul(simd::Splat(outerRow[0]), b0), simd::Mul(simd::Splat(outerRow[1]), b1)),
					simd::Mul(simd::Splat(outerRow[2]), b2)
				),
				simd::Mul(simd::Splat(outerRow[3]), b3)
			);
		}
	} // namespace detail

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
	// Docs/Benchmarks/Core.md), because the compiler overlaps the independent scalar products of neighbouring calls. For many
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
			simd::Transpose4x4(c0, c1, c2, c3); // now c0 is column 0 of the matrix, and so on

			for (u32 i = 0; i < count; ++i)
			{
				const f32* v = &in[i].x;
				const simd::Float4 result = simd::Add
				(
					simd::Add
					(
						simd::Add(simd::Mul(c0, simd::Splat(v[0])), simd::Mul(c1, simd::Splat(v[1]))),
						simd::Mul(c2, simd::Splat(v[2]))
					),
					simd::Mul(c3, simd::Splat(v[3]))
				);

				simd::Store(&out[i].x, result);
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
				simd::Store
				(
					out.m_Values + row * 4,
					detail::CombineRow(outer.m_Values + row * 4, rows.m_Row0, rows.m_Row1, rows.m_Row2, bottom)
				);
			}

			return out;
		}
	}

	namespace detail
	{
		// One child of ComposeAffines: three output rows from the broadcast outer elements and the child's rows.
		inline void ComposeAffineRows(const simd::Float4* splat, simd::Float4 bottom, const AffineRows& rows, f32* result)
		{
			for (u32 row = 0; row < 3; ++row)
			{
				const simd::Float4* s = splat + row * 4;
				simd::Store
				(
					result + row * 4,
					simd::Add
					(
						simd::Add
						(
							simd::Add(simd::Mul(s[0], rows.m_Row0), simd::Mul(s[1], rows.m_Row1)),
							simd::Mul(s[2], rows.m_Row2)
						),
						simd::Mul(s[3], bottom)
					)
				);
			}
		}
	} // namespace detail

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
				detail::ComposeAffineRows(splat, bottom, rows, result);
			}
		}
	}

	// `count` points given as separate x, y and z arrays (struct of arrays) -> transformed points. In place is fine.
	inline void TransformPoints(
		const Affine& a,
		const f32* x,
		const f32* y,
		const f32* z,
		u32 count,
		f32* outX,
		f32* outY,
		f32* outZ
	)
	{
		u32 i = 0;

		if constexpr (simd::ACTIVE_LEVEL != simd::Level::SCALAR)
		{
			const f32* m = a.m_Values;
			const simd::Float4 m0 = simd::Splat(m[0]), m1 = simd::Splat(m[1]), m2 = simd::Splat(m[2]), m3 = simd::Splat(m[3]);

			const simd::Float4 m4 = simd::Splat(m[4]), m5 = simd::Splat(m[5]), m6 = simd::Splat(m[6]), m7 = simd::Splat(m[7]);

			const simd::Float4 m8 = simd::Splat(m[8]), m9 = simd::Splat(m[9]), m10 = simd::Splat(m[10]),
							   m11 = simd::Splat(m[11]);

			for (; i + 4 <= count; i += 4)
			{
				const simd::Float4 px = simd::Load(x + i);
				const simd::Float4 py = simd::Load(y + i);
				const simd::Float4 pz = simd::Load(z + i);
				simd::Store
				(
					outX + i,
					simd::Add(simd::Add(simd::Add(simd::Mul(m0, px), simd::Mul(m1, py)), simd::Mul(m2, pz)), m3)
				);

				simd::Store
				(
					outY + i,
					simd::Add(simd::Add(simd::Add(simd::Mul(m4, px), simd::Mul(m5, py)), simd::Mul(m6, pz)), m7)
				);

				simd::Store
				(
					outZ + i,
					simd::Add(simd::Add(simd::Add(simd::Mul(m8, px), simd::Mul(m9, py)), simd::Mul(m10, pz)), m11)
				);
			}
		}
		scalar::TransformPoints(a, x + i, y + i, z + i, count - i, outX + i, outY + i, outZ + i);
	}

	namespace detail
	{
		// Writes four transformed points from their separate x, y and z lanes.
		inline void StoreVec3Lanes(const f32* resultX, const f32* resultY, const f32* resultZ, Vec3* out)
		{
			for (u32 lane = 0; lane < 4; ++lane)
			{
				out[lane] = { resultX[lane], resultY[lane], resultZ[lane] };
			}
		}
	} // namespace detail

	// The same for an array of Vec3 (struct of arrays is faster: this gathers four points per step). In place is fine.
	inline void TransformPoints(const Affine& a, const Vec3* points, u32 count, Vec3* out)
	{
		u32 i = 0;

		if constexpr (simd::ACTIVE_LEVEL != simd::Level::SCALAR)
		{
			const f32* m = a.m_Values;
			const simd::Float4 m0 = simd::Splat(m[0]), m1 = simd::Splat(m[1]), m2 = simd::Splat(m[2]), m3 = simd::Splat(m[3]);

			const simd::Float4 m4 = simd::Splat(m[4]), m5 = simd::Splat(m[5]), m6 = simd::Splat(m[6]), m7 = simd::Splat(m[7]);

			const simd::Float4 m8 = simd::Splat(m[8]), m9 = simd::Splat(m[9]), m10 = simd::Splat(m[10]),
							   m11 = simd::Splat(m[11]);

			for (; i + 4 <= count; i += 4)
			{
				const Vec3* p = points + i;
				const simd::Float4 px = simd::Set(p[0].x, p[1].x, p[2].x, p[3].x);
				const simd::Float4 py = simd::Set(p[0].y, p[1].y, p[2].y, p[3].y);
				const simd::Float4 pz = simd::Set(p[0].z, p[1].z, p[2].z, p[3].z);
				f32 resultX[4];
				f32 resultY[4];
				f32 resultZ[4];
				simd::Store
				(
					resultX,
					simd::Add(simd::Add(simd::Add(simd::Mul(m0, px), simd::Mul(m1, py)), simd::Mul(m2, pz)), m3)
				);

				simd::Store
				(
					resultY,
					simd::Add(simd::Add(simd::Add(simd::Mul(m4, px), simd::Mul(m5, py)), simd::Mul(m6, pz)), m7)
				);

				simd::Store
				(
					resultZ,
					simd::Add(simd::Add(simd::Add(simd::Mul(m8, px), simd::Mul(m9, py)), simd::Mul(m10, pz)), m11)
				);

				detail::StoreVec3Lanes(resultX, resultY, resultZ, out + i);
			}
		}
		for (; i < count; ++i)
		{
			out[i] = TransformPoint(a, points[i]);
		}
	}

	// The radius bounds the transformed sphere, including under shear; it can be larger than the tight bound.
	inline Sphere TransformSphere(const Sphere& s, const Affine& a)
	{
		if constexpr (simd::ACTIVE_LEVEL == simd::Level::SCALAR)
		{
			return scalar::TransformSphere(s, a);
		}
		else
		{
			const detail::AffineRows rows = detail::LoadAffineRows(a);
			// Centre: lane i of the sum of the transposed products is ((r_i0 * x + r_i1 * y) + r_i2 * z) + r_i3.
			const simd::Float4 point = simd::Set(s.m_Center.x, s.m_Center.y, s.m_Center.z, 1.0f);
			simd::Float4 p0 = simd::Mul(rows.m_Row0, point);
			simd::Float4 p1 = simd::Mul(rows.m_Row1, point);
			simd::Float4 p2 = simd::Mul(rows.m_Row2, point);
			simd::Float4 p3 = simd::Zero();
			simd::Transpose4x4(p0, p1, p2, p3);
			f32 center[4];
			simd::Store(center, simd::Add(simd::Add(simd::Add(p0, p1), p2), p3));
			// Scale, as in MaxAxisScale: lane j of dots(i) is column j . column i of the linear part, and the row sums of
			// their absolute values bound the squared stretch.
			const auto dots = [&](u32 column)
			{
				return simd::Add
				(
					simd::Add
					(
						simd::Mul(rows.m_Row0, simd::Splat(a.m_Values[column])),
						simd::Mul(rows.m_Row1, simd::Splat(a.m_Values[4 + column]))
					),
					simd::Mul(rows.m_Row2, simd::Splat(a.m_Values[8 + column]))
				);
			};

			f32 bounds[4];
			simd::Store(bounds, simd::Add(simd::Add(simd::Abs(dots(0)), simd::Abs(dots(1))), simd::Abs(dots(2))));

			const f32 scale = std::sqrt(std::fmax(bounds[0], std::fmax(bounds[1], bounds[2])));

			return
			{
				{ center[0], center[1], center[2] },
				s.m_Radius * scale,
			};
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
			// Columns of the 3x4 matrix: c0..c2 the linear part, c3 the translation (lane 3 is zero).
			simd::Float4 c0 = simd::Load(a.m_Values);
			simd::Float4 c1 = simd::Load(a.m_Values + 4);
			simd::Float4 c2 = simd::Load(a.m_Values + 8);
			simd::Float4 c3 = simd::Zero();
			simd::Transpose4x4(c0, c1, c2, c3);
			const Vec3 center = (box.m_Min + box.m_Max) * 0.5f;
			const Vec3 extent = (box.m_Max - box.m_Min) * 0.5f;
			const simd::Float4 newCenter = simd::Add
			(
				simd::Add
				(
					simd::Add(simd::Mul(c0, simd::Splat(center.x)), simd::Mul(c1, simd::Splat(center.y))),
					simd::Mul(c2, simd::Splat(center.z))
				),
				c3
			);

			const simd::Float4 newExtent = simd::Add
			(
				simd::Add(simd::Mul(simd::Abs(c0), simd::Splat(extent.x)), simd::Mul(simd::Abs(c1), simd::Splat(extent.y))),
				simd::Mul(simd::Abs(c2), simd::Splat(extent.z))
			);

			f32 low[4];
			f32 high[4];
			simd::Store(low, simd::Sub(newCenter, newExtent));
			simd::Store(high, simd::Add(newCenter, newExtent));

			return
			{
				{ low[0], low[1], low[2] },
				{ high[0], high[1], high[2] },
			};
		}
	}

	namespace detail
	{
		// Appends the rows of one block whose bit is set (and whose pass mask matches); branch-free like the scalar loop.
		// Returns the new written count.
		inline u32 AppendCulledRows(u32 bits, u32 first, u32 lanes, const u32* passMask, u32 passBit, u32* outRows, u32 written)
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

			return written;
		}

#ifdef PRISMLAB_SIMD_HAS_AVX
		// Bit lane of the result is set when sphere `first + lane` is inside all six planes (eight spheres).
		inline u32 InsideSphereBits8(
			const Frustum& frustum,
			const f32* x,
			const f32* y,
			const f32* z,
			const f32* radius,
			u32 first
		)
		{
			const __m256 px = _mm256_loadu_ps(x + first);
			const __m256 py = _mm256_loadu_ps(y + first);
			const __m256 pz = _mm256_loadu_ps(z + first);
			const __m256 pr = _mm256_loadu_ps(radius + first);
			__m256 inside = _mm256_castsi256_ps(_mm256_set1_epi32(-1));

			for (u32 p = 0; p < 6; ++p)
			{
				const f32* plane = frustum.m_Planes[p];
				__m256 distance =
					_mm256_add_ps(_mm256_mul_ps(_mm256_set1_ps(plane[0]), px), _mm256_mul_ps(_mm256_set1_ps(plane[1]), py));

				distance = _mm256_add_ps(distance, _mm256_mul_ps(_mm256_set1_ps(plane[2]), pz));
				distance = _mm256_add_ps(_mm256_add_ps(distance, _mm256_set1_ps(plane[3])), pr);
				inside = _mm256_and_ps(inside, _mm256_cmp_ps(distance, _mm256_setzero_ps(), _CMP_GE_OQ));
			}

			return static_cast<u32>(_mm256_movemask_ps(inside));
		}
#endif

		// The same for four spheres.
		inline u32 InsideSphereBits4(
			const Frustum& frustum,
			const f32* x,
			const f32* y,
			const f32* z,
			const f32* radius,
			u32 first
		)
		{
			const simd::Float4 px = simd::Load(x + first);
			const simd::Float4 py = simd::Load(y + first);
			const simd::Float4 pz = simd::Load(z + first);
			const simd::Float4 pr = simd::Load(radius + first);
			// all lanes true
			simd::Float4 inside = simd::GreaterEqual(simd::Splat(1.0f), simd::Zero());

			for (u32 p = 0; p < 6; ++p)
			{
				const f32* plane = frustum.m_Planes[p];
				simd::Float4 distance = simd::Add(simd::Mul(simd::Splat(plane[0]), px), simd::Mul(simd::Splat(plane[1]), py));

				distance = simd::Add(distance, simd::Mul(simd::Splat(plane[2]), pz));
				distance = simd::Add(simd::Add(distance, simd::Splat(plane[3])), pr);
				inside = simd::And(inside, simd::GreaterEqual(distance, simd::Zero()));
			}

			return simd::MoveMask(inside);
		}
	} // namespace detail

	// Frustum culling of `count` spheres given as separate x, y, z and radius arrays. Writes the ascending indices of the
	// visible ones to `outRows` (room for `count` entries: slot `written` is overwritten for every rejected sphere) and returns how many.
	// `passMask` (may be null) keeps only entries whose mask has `passBit`.
	inline u32 CullSpheres(
		const Frustum& frustum,
		const f32* x,
		const f32* y,
		const f32* z,
		const f32* radius,
		const u32* passMask,
		u32 passBit,
		u32 count,
		u32* outRows
	)
	{
		u32 i = 0;
		u32 written = 0;

		if constexpr (simd::ACTIVE_LEVEL != simd::Level::SCALAR)
		{
#ifdef PRISMLAB_SIMD_HAS_AVX
			for (; i + 8 <= count; i += 8)
			{
				const u32 insideBits = detail::InsideSphereBits8(frustum, x, y, z, radius, i);
				written = detail::AppendCulledRows(insideBits, i, 8, passMask, passBit, outRows, written);
			}
#endif
			for (; i + 4 <= count; i += 4)
			{
				const u32 insideBits = detail::InsideSphereBits4(frustum, x, y, z, radius, i);
				written = detail::AppendCulledRows(insideBits, i, 4, passMask, passBit, outRows, written);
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
	} // namespace scalar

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
	inline constexpr f64 INVERSE_PIVOT_EPSILON = 1e-12;

	namespace detail
	{
		// The row at or below `column` with the largest absolute value in `column`: the partial pivot of Inverse.
		inline u32 FindPivotRow(const f64 (&work)[4][8], u32 column)
		{
			u32 pivotRow = column;

			for (u32 row = column + 1; row < 4; ++row)
			{
				if (std::fabs(work[row][column]) > std::fabs(work[pivotRow][column]))
				{
					pivotRow = row;
				}
			}

			return pivotRow;
		}

		// Subtracts the pivot row `column` from every other row so that `column` is zero outside the diagonal.
		inline void EliminateColumn(f64 (&work)[4][8], u32 column)
		{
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
	} // namespace detail

	// General 4x4 inverse by Gauss-Jordan elimination with partial pivoting, computed in double precision. Returns false and
	// leaves `out` untouched when the matrix is singular (or has a non-finite element). Scalar code: it runs once per camera or
	// per edited object, not per instance.
	inline bool Inverse(const Mat4& m, Mat4& out)
	{
		// An infinite element passes the pivot test and can leave a finite, wrong result: refuse it first.
		for (f32 value : m.m_Values)
		{
			if (!std::isfinite(value))
			{
				return false;
			}
		}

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
			const u32 pivotRow = detail::FindPivotRow(work, column);
			const f64 pivot = work[pivotRow][column];

			if (!(std::fabs(pivot) >= INVERSE_PIVOT_EPSILON)) // also true for NaN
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

			detail::EliminateColumn(work, column);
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
		f32 x = 0.0f;
		f32 y = 0.0f;
		f32 z = 0.0f;
		f32 w = 1.0f;
	};

	// `axis` must be normalized.
	inline Quat QuatFromAxisAngle(Vec3 axis, f32 angleRadians)
	{
		const f32 half = angleRadians * 0.5f;
		const f32 s = std::sin(half);

		return { axis.x * s, axis.y * s, axis.z * s, std::cos(half) };
	}

	// Rotation matrix (column vectors: p' = R * p) of a unit quaternion.
	inline Mat4 QuatToMat4(Quat q)
	{
		const f32 xx = q.x * q.x;
		const f32 yy = q.y * q.y;
		const f32 zz = q.z * q.z;
		const f32 xy = q.x * q.y;
		const f32 xz = q.x * q.z;
		const f32 yz = q.y * q.z;
		const f32 xw = q.x * q.w;
		const f32 yw = q.y * q.w;
		const f32 zw = q.z * q.w;
		Mat4 m;
		const f32 v[16] =
		{
			1.0f - 2.0f * (yy + zz),
			2.0f * (xy - zw),
			2.0f * (xz + yw),
			0.0f,
			2.0f * (xy + zw),
			1.0f - 2.0f * (xx + zz),
			2.0f * (yz - xw),
			0.0f,
			2.0f * (xz - yw),
			2.0f * (yz + xw),
			1.0f - 2.0f * (xx + yy),
			0.0f,
			0.0f,
			0.0f,
			0.0f,
			1.0f,
		};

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
} // namespace core
