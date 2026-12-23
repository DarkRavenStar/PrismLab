// Source/Render/Tangents.h
// Tangent generation with MikkTSpace (ThirdParty/mikktspace, zlib licence): the tangent basis glTF requires normal maps to be
// authored against (the specification says to use MikkTSpace when a file has no tangents). Host-free, tested on every compiler.
// How it fits the engine rules:
//   - Data: tangents are one more per-vertex array of the primitive (ModelPrimitive::m_Tangents, four floats: xyz and the
//     bitangent sign), next to the second UV array; the viewer packs it into its vertex (PackedVertex.h).
//   - Parallel work: GenerateModelTangents runs one task per primitive on the job system the caller passes (MikkTSpace keeps no
//     global state, so primitives are independent); without one they run in order, with the same result.
//   - Memory: MikkTSpace uses the C heap for its scratch arrays during a call and has no allocator hook; nothing it allocates
//     outlives the call, and every array that stays is a caller-owned std::vector.
// USAGE:
//   TangentReport report = GenerateModelTangents(model, &jobSystem);   // only primitives whose material has a normal map
//   // or per primitive:  GenerateTangents(primitive, /*uvSet*/ 0);
// Generating tangents splits vertices where the tangent frame differs (a UV seam, a mirrored island), so the vertex and index
// arrays change; the triangles themselves stay the same.

#pragma once

#include <atomic>

#include "ModelAsset.h"

#include "Jobs/JobSystem.h"

namespace render
{
	// xyz and the bitangent sign (+1 or -1): bitangent = cross(normal, tangent.xyz) * sign
	inline constexpr u32 TANGENT_COMPONENTS = 4;

	struct TangentReport
	{
		u32 m_PrimitiveCount = 0; // primitives considered
		u32 m_GeneratedCount = 0; // primitives that now have tangents made here
		// primitives that already had tangents (from the file) and were left alone
		u32 m_ImportedCount = 0;
		u32 m_VertexCountBefore = 0;
		u32 m_VertexCountAfter = 0; // after splitting at seams
	};

	// Generates MikkTSpace tangents for one primitive from its normals and the UV set `uvSet` (0 = Vertex::m_Uv, 1 =
	// ModelPrimitive::m_SecondUv). Splits vertices where the frame differs and fills m_Tangents. False (primitive unchanged) when the
	// mesh is empty, the UV set is missing, the positions have no finite non-zero extent or MikkTSpace fails.
	bool GenerateTangents(ModelPrimitive& primitive, u32 uvSet);

	// For every primitive whose material has a normal texture and which has no tangents yet: GenerateTangents with the UV set
	// the normal texture reads. Once `cancel` is set the primitives not begun yet are left out.
	TangentReport GenerateModelTangents
	(
		ModelAsset& model,
		jobs::JobSystem* jobSystem,
		const std::atomic<bool>* cancel = nullptr
	);
} // namespace render
