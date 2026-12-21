// Source/Render/Tests/CullMeshFindingsTests.cpp
// Host-free regression tests for mesh optimization attribute preservation during LOD simplification.

#include <cstddef>

#include "doctest/doctest.h"

#include "Render/MeshOptimize.h"

namespace
{
	// Flat 8 x 8 quad grid (128 triangles) whose border vertices stay locked while interior vertices carry zero geometric
	// curvature. A central 3 x 3 interior patch has a 90-degree normal change and a distinct UV so attribute-aware
	// simplification preserves it while still simplifying the surrounding uniform region.
	constexpr u32 GRID_CELLS = 8;
	constexpr u32 GRID_VERTICES = GRID_CELLS + 1;
	constexpr u32 PATCH_MIN_INDEX = 3;
	constexpr u32 PATCH_MAX_INDEX = 5;
	constexpr f32 FEATURE_THRESHOLD = 0.5f;
	constexpr f32 AGGRESSIVE_LOD_RATIO = 0.1f;
	constexpr f32 FEATURE_LOD_TARGET_ERROR = 0.05f;

	render::ModelPrimitive MakeFlatGridWithInteriorAttributePatch()
	{
		render::ModelPrimitive primitive;
		render::MeshGeometry& mesh = primitive.m_Mesh;
		mesh.m_Vertices.reserve(static_cast<size_t>(GRID_VERTICES) * GRID_VERTICES);
		mesh.m_Indices.reserve(static_cast<size_t>(GRID_CELLS) * GRID_CELLS * 6);
		const f32 inverseCells = 1.0f / static_cast<f32>(GRID_CELLS);

		for (u32 iy = 0; iy < GRID_VERTICES; ++iy)
		{
			const bool inPatchY = iy >= PATCH_MIN_INDEX && iy <= PATCH_MAX_INDEX;

			for (u32 ix = 0; ix < GRID_VERTICES; ++ix)
			{
				const bool inPatchX = ix >= PATCH_MIN_INDEX && ix <= PATCH_MAX_INDEX;
				const bool isPatchVertex = inPatchX && inPatchY;

				render::Vertex vertex;
				vertex.m_Position[0] = static_cast<f32>(ix) * inverseCells;
				vertex.m_Position[1] = static_cast<f32>(iy) * inverseCells;
				vertex.m_Position[2] = 0.0f;

				if (isPatchVertex)
				{
					vertex.m_Normal[0] = 0.0f;
					vertex.m_Normal[1] = 1.0f;
					vertex.m_Normal[2] = 0.0f;
					vertex.m_Uv[0] = 1.0f;
					vertex.m_Uv[1] = 1.0f;
				}
				else
				{
					vertex.m_Normal[0] = 0.0f;
					vertex.m_Normal[1] = 0.0f;
					vertex.m_Normal[2] = 1.0f;
					vertex.m_Uv[0] = 0.0f;
					vertex.m_Uv[1] = 0.0f;
				}

				mesh.m_Vertices.push_back(vertex);
			}
		}

		for (u32 iy = 0; iy < GRID_CELLS; ++iy)
		{
			for (u32 ix = 0; ix < GRID_CELLS; ++ix)
			{
				const u32 v00 = iy * GRID_VERTICES + ix;
				const u32 v10 = v00 + 1;
				const u32 v01 = v00 + GRID_VERTICES;
				const u32 v11 = v01 + 1;
				mesh.m_Indices.push_back(v00);
				mesh.m_Indices.push_back(v10);
				mesh.m_Indices.push_back(v11);
				mesh.m_Indices.push_back(v00);
				mesh.m_Indices.push_back(v11);
				mesh.m_Indices.push_back(v01);
			}
		}

		return primitive;
	}
} // namespace

TEST_CASE("LodSimplificationPreservesInteriorNormalAndUvFeatures")
{
	render::ModelPrimitive primitive = MakeFlatGridWithInteriorAttributePatch();
	const u32 fullIndexCount = static_cast<u32>(primitive.m_Mesh.m_Indices.size());

	render::MeshOptimizeOptions options;
	options.m_LodCount = 1;
	options.m_LodIndexRatio = AGGRESSIVE_LOD_RATIO;
	options.m_LodTargetError = FEATURE_LOD_TARGET_ERROR;

	render::OptimizePrimitive(primitive, options);
	REQUIRE(!primitive.m_Lods.empty());

	const render::MeshLOD& lod = primitive.m_Lods[0];
	REQUIRE(lod.m_FirstIndex + lod.m_IndexCount <= primitive.m_LodIndices.size());
	CHECK(lod.m_IndexCount < fullIndexCount);

	u32 preservedPatchCorners = 0;

	for (u32 i = 0; i < lod.m_IndexCount; ++i)
	{
		const u32 vertexIndex = primitive.m_LodIndices[lod.m_FirstIndex + i];
		REQUIRE(vertexIndex < primitive.m_Mesh.m_Vertices.size());

		const render::Vertex& vertex = primitive.m_Mesh.m_Vertices[vertexIndex];
		const bool hasPatchNormal = vertex.m_Normal[1] > FEATURE_THRESHOLD;
		const bool hasPatchUv = vertex.m_Uv[0] > FEATURE_THRESHOLD;

		if (hasPatchNormal && hasPatchUv)
		{
			++preservedPatchCorners;
		}
	}

	// Position-only simplification collapses every flat interior vertex onto the locked border (0 preserved corners);
	// attribute-aware simplification keeps the interior normal/UV feature intact.
	CHECK(preservedPatchCorners > 0);
}
