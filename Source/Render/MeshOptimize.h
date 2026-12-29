// Source/Render/MeshOptimize.h
// Mesh optimisation on meshoptimizer behind plain data and free functions.
//
// What it does:
//   - Vertex cache order, vertex fetch order and simplified levels of detail for a ModelPrimitive.
//   - meshoptimizer is 1.2, in ThirdParty/meshoptimizer, MIT.
//   - Host-free, tested on every compiler.
//
// Parallel work:
//   - OptimizeModel runs one task per primitive on the job system the caller passes.
//   - Each task rewrites only its own primitive.
//   - Without a job system the primitives are done one after the other, with the same result.
//   - meshoptimizer starts no threads of its own.
//
// Memory:
//   - meshoptimizer has no per-call allocator (only a process-wide meshopt_setAllocator hook), so this wrapper never calls it.
//   - The library allocates short-lived scratch inside a call.
//   - Every buffer that outlives a call is a caller-owned std::vector filled through the library's destination pointers.
//
// Settings: MeshOptimizeOptions is metagen-reflected (inspector and JSON).
//
// USAGE:
//   MeshOptimizeOptions options;  options.m_LodCount = 3;
//   OptimizeReport report = OptimizeModel(model, options, &jobSystem);     // report.m_Before / m_After: ACMR, overfetch
//   u32 level = SelectLOD(primitive, worldScale, distanceToCamera, pixelsPerWorldUnitAtOne);   // 0 = full detail

#pragma once

#include <atomic>

#include "ModelAsset.h"

#include "Jobs/JobSystem.h"
#include "Reflect/MetaTags.h"

namespace render
{
	inline constexpr u32 MAX_MESH_LODS = 8;
	// the FIFO size meshoptimizer's ACMR figure is quoted for
	inline constexpr u32 VERTEX_CACHE_ANALYSIS_SIZE = 16;
	// a level is used while its simplification error stays under this many pixels
	inline constexpr f32 LOD_MAX_ERROR_PIXELS = 1.0f;

	META_STRUCT(inspect)

	struct MeshOptimizeOptions
	{
		META_PROPERTY(tooltip = "Reorder triangles for the GPU post-transform vertex cache (meshopt_optimizeVertexCache)")
		bool m_IsCacheOptimized = true;

		META_PROPERTY
		(
			tooltip =
				"Reorder vertices in the order they are first used, so the vertex fetch reads linearly (meshopt_optimizeVertexFetchRemap)"
		)
		bool m_IsFetchOptimized = true;

		META_PROPERTY(min = 0, max = 8, tooltip = "Extra simplified levels per primitive; 0 keeps the full mesh only")
		u32 m_LodCount = 0;

		META_PROPERTY
		(
			ui.drag,
			min = 0.05f,
			max = 0.9f,
			step = 0.01f,
			tooltip = "Each level keeps this fraction of the previous level's indices"
		)
		f32 m_LodIndexRatio = 0.5f;

		META_PROPERTY
		(
			ui.drag,
			min = 0.0f,
			max = 1.0f,
			step = 0.005f,
			tooltip = "Largest allowed error of a level, as a fraction of the mesh extent"
		)
		f32 m_LodTargetError = 0.05f;

		META_PROPERTY
		(
			tooltip =
				"Count normal and UV in the error of a level, not only the position (meshopt_simplifyWithAttributes); off = position only"
		)
		bool m_IsLodAttributeAware = true;
	};

	// Vertex cache and fetch figures of one mesh (lower is better): ACMR = vertices transformed per triangle with a 16-entry FIFO
	// cache (the ideal is 0.5, an unordered mesh is near 3); overfetch = bytes the vertex fetch reads / bytes of the buffer.
	struct MeshQuality
	{
		u32 m_VertexCount = 0;
		u32 m_IndexCount = 0;
		f32 m_AverageCacheMissRatio = 0.0f;
		f32 m_Overfetch = 0.0f;
	};

	// Empty vertex or index arrays yield zero cache and fetch figures.
	MeshQuality AnalyzeMeshQuality(const MeshGeometry& mesh);

	struct OptimizeReport
	{
		u32 m_PrimitiveCount = 0;
		u32 m_LodLevelCount = 0; // levels created in all primitives
		// index-weighted average over the primitives, vertex and index counts summed
		MeshQuality m_Before;
		MeshQuality m_After;
	};

	// Reorders the primitive's indices and vertices and builds its LOD levels.
	//
	// How it works:
	//   - The second UV stream and every other per-vertex array of the primitive follows the new order.
	//   - The levels replace any it had (none with m_LodCount 0).
	//   - Appearance does not change: the triangles are the same.
	//
	// Levels:
	//   - They are simplified as if corners equal in position, normal and UV were one vertex (the tangent is ignored).
	//   - So a mesh stored with one vertex per triangle corner still gets levels.
	//   - A level's indices point at existing vertices.
	//
	// m_IsLodAttributeAware (the default):
	//   - The error of a collapse also counts how far it bends the normal and the UV.
	//   - So hard edges and texture islands survive longer than flat, evenly mapped areas.
	//   - The weights are in MeshOptimize.cpp.
	//
	// Returns:
	//   - How many times a simplification was asked for a level.
	//   - It is 0 when no level was asked for, and for a mesh too small to have one.
	//   - So a test can see in every build that a too-small mesh asks for none.
	u32 OptimizePrimitive(ModelPrimitive& primitive, const MeshOptimizeOptions& options);

	// The index count the next level of a mesh with `indexCount` indices aims for: `indexRatio` of them rounded down to whole
	// triangles, and never under twelve (four triangles). 0 when that is not below `indexCount`: the mesh is too small for
	// a level, and meshopt_simplify would be asked for more indices than it has. A ratio that is NaN or not above 0 gives the
	// minimum, a ratio above 1 asks for no reduction (0), and an `indexCount` above the 32-bit range gets no level (0).
	size_t LODTargetIndexCount(size_t indexCount, f32 indexRatio);

	// OptimizePrimitive for every primitive of the model, in parallel when `jobSystem` is set. Once `cancel` is set the
	// primitives not begun yet stay as they are.
	OptimizeReport OptimizeModel
	(
		ModelAsset& model,
		const MeshOptimizeOptions& options,
		jobs::JobSystem* jobSystem,
		const std::atomic<bool>* cancel = nullptr
	);

	// Level to draw: 0 is the full mesh, k > 0 is m_Lods[k - 1]. `worldScale` converts the mesh's local error to world units (the
	// largest axis scale of the instance), `distance` is the eye to the instance centre, `pixelsPerWorldUnit` the pixels one world
	// unit covers at distance 1 (viewport height / (2 tan(fov / 2))). The coarsest level whose error stays under
	// LOD_MAX_ERROR_PIXELS wins.
	u32 SelectLOD(const ModelPrimitive& primitive, f32 worldScale, f32 distance, f32 pixelsPerWorldUnit);

	// The same choice from the errors of the levels alone (finest first), for callers that keep them in their own tables, with
	// the tolerance in pixels as an argument (the model viewer scales LOD_MAX_ERROR_PIXELS with the thermal policy, Thermal.h
	// GetLODErrorScale). A tolerance of 0 or less always gives the full mesh.
	u32 SelectLODByErrors
	(
		const f32* errors,
		u32 levelCount,
		f32 worldScale,
		f32 distance,
		f32 pixelsPerWorldUnit,
		f32 maxErrorPixels = LOD_MAX_ERROR_PIXELS
	);
} // namespace render
