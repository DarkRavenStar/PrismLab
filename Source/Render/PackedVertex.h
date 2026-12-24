// Source/Render/PackedVertex.h
// The model viewer's vertex: 28 bytes in one stream. The position stays 32-bit float; the normal and the tangent are
// octahedral codes of two signed 16-bit values each, and the texture coordinates are half floats. Shaders/PBR.hlsl decodes
// the directions (OctahedralDecode, DecodeTangent). Host-free, tested on every compiler.
// Precision: a decoded direction is within 0.01 degrees of the original. A half float has 11 significant bits, so the step
// between two texture coordinates doubles with their size: 1/2048 just below 1, 1/32 between 32 and 64.

#pragma once

#include <vector>

#include "ModelAsset.h"

#include "Core/Array.h"
#include "Core/BasicTypes.h"
#include "Core/Math.h"

namespace render
{
	inline constexpr i16 SNORM16_MAX = 32767; // the value a SHORT2_NORM attribute reads as 1
	// Both values of the tangent code of a vertex without a tangent. Mirror of PACKED_NO_TANGENT in Shaders/PBR.hlsl.
	inline constexpr i16 PACKED_NO_TANGENT = -SNORM16_MAX;

	struct PackedVertex
	{
		f32 m_Position[3] = {};
		i16 m_Normal[2] = {}; // octahedral
		// Octahedral. The lowest bit of the second value is set for a negative bitangent sign. Both PACKED_NO_TANGENT: none.
		i16 m_Tangent[2] = { PACKED_NO_TANGENT, PACKED_NO_TANGENT };
		u16 m_Uv0[2] = {}; // half floats
		u16 m_Uv1[2] = {}; // half floats; zero when the primitive has no TEXCOORD_1
	};

	static_assert(sizeof(PackedVertex) == 28);

	// The octahedral code of a direction of any length: it is projected onto the octahedron |x| + |y| + |z| = 1, whose lower half
	// is folded out into the corners of the square [-1, 1]^2. A direction without length gets the code of +Z.
	void EncodeOctahedral(core::Vec3 direction, i16 (&code)[2]);

	// The unit direction of an octahedral code, as the vertex shader computes it.
	core::Vec3 DecodeOctahedral(const i16 (&code)[2]);

	// `secondUv` (2 floats) and `tangent` (4 floats: xyz and the bitangent sign) are null when the vertex has none. A tangent
	// shorter than half a unit is no direction either: it packs as none.
	PackedVertex PackVertex(const Vertex& vertex, const f32* secondUv, const f32* tangent);

	// The packed vertices of every primitive of a model, back to back: the viewer's one vertex buffer.
	struct PackedModelVertices
	{
		std::vector<PackedVertex> m_Vertices;
		// per ModelAsset::m_Primitives element: its first vertex; its indices count from there
		std::vector<u32> m_BaseVertices;
	};

	// Fills caller-owned arrays; false if either allocation fails.
	[[nodiscard]] bool PackModelVertices
	(
		const ModelAsset& model,
		core::Array<PackedVertex>& vertices,
		core::Array<u32>& baseVertices
	);

	// An attribute array of the wrong size counts as absent.
	PackedModelVertices PackModelVertices(const ModelAsset& model);

	// Full-precision texture coordinates for widely tiled models: the vertex keeps half-float UVs.
	// Float UVs would make it 32 bytes for one set and 36 for two. Measured error of a half float: 0.25 texel of a
	// 1024 texture for coordinates in [0, 1], doubling each time the largest coordinate doubles (4 texels at 16 tiles);
	// the four sample models stay in [0, 1]. The viewer therefore keeps the half floats and warns when a model reaches
	// HALF_UV_WARNING_TEXELS.
	inline constexpr f32 HALF_UV_WARNING_TEXELS = 0.5f;

	// The largest distance, in texels of the model's largest image, between a UV (set 0 or 1) and its half float, enlarged by
	// the texture transforms of the primitive's material; 0 for a model without images. The distance is half the step between
	// two neighbouring half floats at the largest coordinate.
	f32 WorstHalfUVErrorInTexels(const ModelAsset& model);
} // namespace render
