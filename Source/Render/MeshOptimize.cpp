// Source/Render/MeshOptimize.cpp

#include "MeshOptimize.h"

#include <algorithm>
#include <cmath>
#include <cstddef> // offsetof
#include <limits>

#include "meshoptimizer.h"

namespace
{

	// a level that keeps more than this fraction of the previous indices is not worth a level
	constexpr f32 LOD_MIN_REDUCTION = 0.95f;
	constexpr size_t MIN_LOD_INDICES = 12; // below this (four triangles) a level is not made
	// MeshLOD::m_IndexCount and the level indices are 32-bit: a mesh with more indices than this gets no level, and a target
	// never has to be computed from a count a 64-bit float product could not hold exactly.
	constexpr size_t MAXIMUM_LOD_INDEX_COUNT = std::numeric_limits<u32>::max();
	constexpr u32 SECOND_UV_COMPONENTS = 2;
	constexpr u32 TANGENT_FLOATS = 4;
	constexpr size_t MAXIMUM_SHADOW_STREAM_COUNT = 3; // the vertex, the second UV and the bitangent sign

	// Reorders one per-vertex float array (`components` floats per vertex) with the remap table of the fetch optimisation.
	void RemapFloatStream(
		std::vector<f32>& stream,
		size_t vertexCount,
		size_t components,
		const std::vector<u32>& remap,
		size_t newVertexCount
	)
	{
		if (stream.size() != vertexCount * components)
		{
			return; // the primitive has no such stream
		}

		std::vector<f32> reordered(newVertexCount * components);
		meshopt_remapVertexBuffer(reordered.data(), stream.data(), vertexCount, components * sizeof(f32), remap.data());

		stream.swap(reordered);
	}

	// The indices the levels are simplified from: corners equal in position, normal, UV and second UV share one
	// index (the first vertex that has them; meshopt_generateShadowIndexBufferMulti), the direction of the tangent is left
	// out. Why: a file may store one vertex per triangle corner with a tangent per face (SciFiHelmet_1k.glb: 70,074
	// vertices, 14,085 distinct without the tangent, 70,056 with it). There every corner is its own vertex,
	// meshopt_simplify finds no edge it may collapse, and the model would get no levels of detail. A level is approximate
	// anyway; its corners take the tangent of the vertex they share. The full mesh keeps its own indices.
	// The bitangent sign counts: where two halves use one part of the texture mirrored, the vertices of the seam differ only
	// in the tangent, and a corner with the frame of the other half would turn the relief of its triangle inside out.
	// meshopt_simplifyWithAttributes must see only the vertices these indices use (meshopt_SimplifySparse): it groups vertices
	// by position, and the corner copies no index points at any more would count as extra attribute wedges and lock every
	// vertex that has them. The sparse mode measures the error against the extent of the vertices in use
	// (meshoptimizer.h); BuildLods scales it by the whole mesh's extent, which is the same or larger, so a level's error
	// is never understated.
	constexpr u32 SIMPLIFY_OPTIONS = meshopt_SimplifyLockBorder | meshopt_SimplifySparse;

	std::vector<u32> SimplificationIndices(const render::ModelPrimitive& primitive)
	{
		const render::MeshGeometry& mesh = primitive.m_Mesh;
		const size_t vertexCount = mesh.m_Vertices.size();
		std::vector<f32> bitangentSigns;

		if (primitive.m_Tangents.size() == vertexCount * TANGENT_FLOATS)
		{
			bitangentSigns.resize(vertexCount);

			for (size_t i = 0; i < vertexCount; ++i)
			{
				bitangentSigns[i] = primitive.m_Tangents[i * TANGENT_FLOATS + TANGENT_FLOATS - 1] < 0.0f ? -1.0f : 1.0f;
			}
		}

		meshopt_Stream streams[MAXIMUM_SHADOW_STREAM_COUNT] =
		{
			{
				.data = mesh.m_Vertices.data(),
				.size = offsetof(render::Vertex, m_Tangent), // position, normal, UV
				.stride = sizeof(render::Vertex),
			},
			{
				.data = primitive.m_SecondUv.data(),
				.size = SECOND_UV_COMPONENTS * sizeof(f32),
				.stride = SECOND_UV_COMPONENTS * sizeof(f32),
			},
		};

		const bool hasSecondUv = primitive.m_SecondUv.size() == vertexCount * SECOND_UV_COMPONENTS;
		size_t streamCount = hasSecondUv ? 2 : 1;

		if (!bitangentSigns.empty())
		{
			streams[streamCount] =
			{
				.data = bitangentSigns.data(),
				.size = sizeof(f32),
				.stride = sizeof(f32),
			};

			++streamCount;
		}

		std::vector<u32> shadow(mesh.m_Indices.size());
		meshopt_generateShadowIndexBufferMulti
		(
			shadow.data(),
			mesh.m_Indices.data(),
			mesh.m_Indices.size(),
			vertexCount,
			streams,
			streamCount
		);

		return shadow;
	}

	// The attributes of a level's error: the vertex normal (3 floats) and the first UV (2 floats), which lie one after the
	// other in render::Vertex, so one pointer to the first normal with the stride sizeof(Vertex) addresses all five. The
	// tangent and the second UV are not part of it (the tangent is already left out of SimplificationIndices).
	constexpr u32 LOD_ATTRIBUTE_COUNT = 5;
	static_assert(offsetof(render::Vertex, m_Uv) == offsetof(render::Vertex, m_Normal) + 3 * sizeof(f32));
	static_assert(offsetof(render::Vertex, m_Uv) + 2 * sizeof(f32) == offsetof(render::Vertex, m_Tangent));

	// Attribute weights of meshopt_simplifyWithAttributes (all in this one place; each is the weight of one float, and the
	// error of a collapse adds the weighted attribute error to the position error, see meshoptimizer.h: "the weights
	// determine relative priority of attributes between each other and wrt position").
	// The UV counts ten times the normal: the "Simplification" section of the meshoptimizer README
	// (https://github.com/zeux/meshoptimizer#simplification; the copy in ThirdParty/meshoptimizer/README.md is only a
	// pointer, not the manual) recommends about 1 for normals and 10 to 100 for texture coordinates.
	// Both are 0.03 of that against the position, because the error does two jobs here: it orders the collapses, and
	// SelectLOD draws a level only while its error stays under one pixel. With 1 and 10 the error of a level of a real model is
	// mostly normal error, three times the distance the surface moved and more, so a finer level than the pixels need is
	// drawn: 10,000 copies of SciFiHelmet_1k.glb drew 17.6 million triangles instead of 5.3 million, which exhausts the
	// memory a tile GPU keeps its geometry in and loses the device. With 0.03 and 0.3 they draw 5.4 million. A level then keeps
	// the normals only a little closer than one made from the positions alone, and much closer where the surface is flat and
	// only the normals bend (MeshOptimizeTests.cpp).
	constexpr f32 LOD_NORMAL_WEIGHT = 0.03f;
	constexpr f32 LOD_UV_WEIGHT = 0.3f;
	constexpr f32 LOD_ATTRIBUTE_WEIGHTS[LOD_ATTRIBUTE_COUNT] =
	{
		LOD_NORMAL_WEIGHT,
		LOD_NORMAL_WEIGHT,
		LOD_NORMAL_WEIGHT,
		LOD_UV_WEIGHT,
		LOD_UV_WEIGHT,
	};

	// One simplification step from `current` (indices that SimplificationIndices made) towards `target` indices; returns the
	// number of indices kept in `simplified` and the step's error in `stepError`. Attribute aware: normal and UV count in the
	// error; else the position alone does.
	size_t SimplifyStep(
		std::vector<u32>& simplified,
		const std::vector<u32>& current,
		const render::MeshGeometry& mesh,
		size_t target,
		const render::MeshOptimizeOptions& options,
		f32& stepError
	)
	{
		const f32* positions = mesh.m_Vertices[0].m_Position;

		if (!options.m_IsLodAttributeAware)
		{
			return meshopt_simplify
			(
				simplified.data(),
				current.data(),
				current.size(),
				positions,
				mesh.m_Vertices.size(),
				sizeof(render::Vertex),
				target,
				options.m_LodTargetError,
				SIMPLIFY_OPTIONS,
				&stepError
			);
		}

		return meshopt_simplifyWithAttributes
		(
			simplified.data(),
			current.data(),
			current.size(),
			positions,
			mesh.m_Vertices.size(),
			sizeof(render::Vertex),
			mesh.m_Vertices[0].m_Normal,
			sizeof(render::Vertex),
			LOD_ATTRIBUTE_WEIGHTS,
			LOD_ATTRIBUTE_COUNT,
			nullptr, // no vertex is locked beyond the border (SIMPLIFY_OPTIONS)
			target,
			options.m_LodTargetError,
			SIMPLIFY_OPTIONS,
			&stepError
		);
	}

	// Builds the levels; returns how many times meshopt_simplifyWithAttributes was asked for one.
	u32 BuildLods(render::ModelPrimitive& primitive, const render::MeshOptimizeOptions& options)
	{
		const render::MeshGeometry& mesh = primitive.m_Mesh;
		const size_t vertexCount = mesh.m_Vertices.size();
		const f32* positions = mesh.m_Vertices[0].m_Position;
		const f32 scale = meshopt_simplifyScale(positions, vertexCount, sizeof(render::Vertex));
		const u32 levelCount = std::min(options.m_LodCount, render::MAX_MESH_LODS);
		std::vector<u32> current = SimplificationIndices(primitive);
		f32 accumulatedError = 0.0f;
		u32 simplifyCallCount = 0;

		for (u32 level = 0; level < levelCount; ++level)
		{
			const size_t target = render::LODTargetIndexCount(current.size(), options.m_LodIndexRatio);

			if (target == 0)
			{
				break; // a mesh this small has no level to make
			}

			std::vector<u32> simplified(current.size());
			f32 stepError = 0.0f;
			++simplifyCallCount;
			const size_t kept = SimplifyStep(simplified, current, mesh, target, options, stepError);

			const bool isTooSmall = kept < MIN_LOD_INDICES;
			const f32 maxKeptCount = static_cast<f32>(current.size()) * LOD_MIN_REDUCTION;
			const bool isReductionTooSmall = static_cast<f32>(kept) > maxKeptCount;

			if (isTooSmall || isReductionTooSmall)
			{
				break; // the mesh cannot be reduced further within the error limit
			}

			simplified.resize(kept);
			meshopt_optimizeVertexCache(simplified.data(), simplified.data(), kept, vertexCount);

			// an upper bound: the error of each step adds to the one before; with attributes a step's error also holds the
			// weighted normal and UV error, so it is never below the position error of the same collapses
			accumulatedError += stepError * scale;
			primitive.m_Lods.push_back({ .m_FirstIndex =
				static_cast<u32>(primitive.m_LodIndices.size()),
										 .m_IndexCount = static_cast<u32>(kept),
										 .m_Error = accumulatedError });

			primitive.m_LodIndices.insert(primitive.m_LodIndices.end(), simplified.begin(), simplified.end());

			current.swap(simplified);
		}

		return simplifyCallCount;
	}
} // namespace

namespace render
{
	MeshQuality AnalyzeMeshQuality(const render::MeshGeometry& mesh)
	{
		MeshQuality quality;
		quality.m_VertexCount = static_cast<u32>(mesh.m_Vertices.size());
		quality.m_IndexCount = static_cast<u32>(mesh.m_Indices.size());

		const bool hasNoIndices = mesh.m_Indices.empty();
		const bool hasNoVertices = mesh.m_Vertices.empty();

		if (hasNoIndices || hasNoVertices)
		{
			return quality;
		}

		const meshopt_VertexCacheStatistics cache = meshopt_analyzeVertexCache
		(
			mesh.m_Indices.data(),
			mesh.m_Indices.size(),
			mesh.m_Vertices.size(),
			VERTEX_CACHE_ANALYSIS_SIZE,
			0,
			0
		);

		const meshopt_VertexFetchStatistics fetch = meshopt_analyzeVertexFetch
		(
			mesh.m_Indices.data(),
			mesh.m_Indices.size(),
			mesh.m_Vertices.size(),
			sizeof(render::Vertex)
		);

		quality.m_AverageCacheMissRatio = cache.acmr;
		quality.m_Overfetch = fetch.overfetch;

		return quality;
	}

	size_t LODTargetIndexCount(size_t indexCount, f32 indexRatio)
	{
		if (indexCount > MAXIMUM_LOD_INDEX_COUNT)
		{
			return 0;
		}

		// A ratio that is not above 0 (negative or NaN) keeps the minimum; a ratio above 1 asks for no reduction. The product is
		// then between 0 and a 32-bit count in a 64-bit float, so the cast to a size cannot overflow or be undefined.
		const f64 ratio = indexRatio > 0.0f ? std::min<f64>(indexRatio, 1.0) : 0.0;
		const size_t ratioTarget = static_cast<size_t>(static_cast<f64>(indexCount) * ratio) / 3 * 3;
		const size_t target = std::max<size_t>(MIN_LOD_INDICES, ratioTarget);

		return target < indexCount ? target : 0;
	}

	u32 OptimizePrimitive(render::ModelPrimitive& primitive, const render::MeshOptimizeOptions& options)
	{
		render::MeshGeometry& mesh = primitive.m_Mesh;
		const size_t vertexCount = mesh.m_Vertices.size();

		const size_t indexCount = mesh.m_Indices.size();

		if (indexCount < 3 || vertexCount == 0)
		{
			return 0;
		}

		// Old levels index the old vertex order: they go whether or not new ones are asked for.
		primitive.m_Lods.clear();
		primitive.m_LodIndices.clear();

		if (options.m_IsCacheOptimized)
		{
			meshopt_optimizeVertexCache(mesh.m_Indices.data(), mesh.m_Indices.data(), mesh.m_Indices.size(), vertexCount);
		}

		if (options.m_IsFetchOptimized)
		{
			// The remap lists every vertex in the order the (cache optimised) triangles first use it; unused vertices are dropped.
			std::vector<u32> remap(vertexCount);
			const size_t newVertexCount =
				meshopt_optimizeVertexFetchRemap(remap.data(), mesh.m_Indices.data(), mesh.m_Indices.size(), vertexCount);

			std::vector<u32> newIndices(mesh.m_Indices.size());
			meshopt_remapIndexBuffer(newIndices.data(), mesh.m_Indices.data(), mesh.m_Indices.size(), remap.data());

			std::vector<render::Vertex> newVertices(newVertexCount);
			meshopt_remapVertexBuffer
			(
				newVertices.data(),
				mesh.m_Vertices.data(),
				vertexCount,
				sizeof(render::Vertex),
				remap.data()
			);

			RemapFloatStream(primitive.m_SecondUv, vertexCount, SECOND_UV_COMPONENTS, remap, newVertexCount);

			RemapFloatStream(primitive.m_Tangents, vertexCount, TANGENT_FLOATS, remap, newVertexCount);

			mesh.m_Indices.swap(newIndices);
			mesh.m_Vertices.swap(newVertices);
		}

		ComputeBoundingSphere(mesh);

		const bool hasVerticesLeft = !mesh.m_Vertices.empty();

		if (options.m_LodCount > 0 && hasVerticesLeft)
		{
			return BuildLods(primitive, options);
		}

		return 0;
	}

	OptimizeReport OptimizeModel(
		ModelAsset& model,
		const render::MeshOptimizeOptions& options,
		jobs::JobSystem* jobSystem,
		const std::atomic<bool>* cancel
	)
	{
		const u32 count = static_cast<u32>(model.m_Primitives.size());
		std::vector<MeshQuality> before(count);
		std::vector<MeshQuality> after(count);
		const auto optimizeRange = [&](u32 begin, u32 end, u32)
		{
			// each task touches only its own primitive and its own report slots
			for (u32 i = begin; i < end && !IsImportCancelRequested(cancel); ++i)
			{
				before[i] = AnalyzeMeshQuality(model.m_Primitives[i].m_Mesh);
				OptimizePrimitive(model.m_Primitives[i], options);
				after[i] = AnalyzeMeshQuality(model.m_Primitives[i].m_Mesh);
			}
		};

		jobs::ParallelFor(jobSystem, "optimize meshes", count, 1, optimizeRange);
		OptimizeReport report;
		report.m_PrimitiveCount = count;
		f64 beforeAcmr = 0.0;
		f64 afterAcmr = 0.0;
		f64 beforeOverfetch = 0.0;
		f64 afterOverfetch = 0.0;

		for (u32 i = 0; i < count; ++i)
		{
			const f64 beforeWeight = before[i].m_IndexCount;
			const f64 afterWeight = after[i].m_IndexCount;
			beforeAcmr += before[i].m_AverageCacheMissRatio * beforeWeight;
			afterAcmr += after[i].m_AverageCacheMissRatio * afterWeight;
			beforeOverfetch += before[i].m_Overfetch * beforeWeight;
			afterOverfetch += after[i].m_Overfetch * afterWeight;
			report.m_Before.m_VertexCount += before[i].m_VertexCount;
			report.m_Before.m_IndexCount += before[i].m_IndexCount;
			report.m_After.m_VertexCount += after[i].m_VertexCount;
			report.m_After.m_IndexCount += after[i].m_IndexCount;
			report.m_LodLevelCount += static_cast<u32>(model.m_Primitives[i].m_Lods.size());
		}

		if (report.m_Before.m_IndexCount > 0)
		{
			report.m_Before.m_AverageCacheMissRatio = static_cast<f32>(beforeAcmr / report.m_Before.m_IndexCount);

			report.m_Before.m_Overfetch = static_cast<f32>(beforeOverfetch / report.m_Before.m_IndexCount);
		}

		if (report.m_After.m_IndexCount > 0)
		{
			report.m_After.m_AverageCacheMissRatio = static_cast<f32>(afterAcmr / report.m_After.m_IndexCount);

			report.m_After.m_Overfetch = static_cast<f32>(afterOverfetch / report.m_After.m_IndexCount);
		}

		return report;
	}

	u32 SelectLOD(const render::ModelPrimitive& primitive, f32 worldScale, f32 distance, f32 pixelsPerWorldUnit)
	{
		std::vector<f32> errors;

		for (const MeshLOD& lod : primitive.m_Lods)
		{
			errors.push_back(lod.m_Error);
		}

		return SelectLODByErrors(errors.data(), static_cast<u32>(errors.size()), worldScale, distance, pixelsPerWorldUnit);
	}

	u32 SelectLODByErrors(
		const f32* errors,
		u32 levelCount,
		f32 worldScale,
		f32 distance,
		f32 pixelsPerWorldUnit,
		f32 maxErrorPixels
	)
	{
		u32 chosen = 0;

		if (!(maxErrorPixels > 0.0f))
		{
			return chosen;
		}

		const f32 safeDistance = std::fmax(distance, 1e-4f);

		for (u32 level = 0; level < levelCount; ++level)
		{
			const f32 errorPixels = errors[level] * worldScale / safeDistance * pixelsPerWorldUnit;

			if (errorPixels > maxErrorPixels)
			{
				break; // coarser levels have larger errors
			}

			chosen = level + 1;
		}

		return chosen;
	}
} // namespace render
