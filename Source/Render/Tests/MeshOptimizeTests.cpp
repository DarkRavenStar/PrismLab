// Source/Render/Tests/MeshOptimizeTests.cpp
// Host-free tests of the meshoptimizer wrapper: the triangles stay the same, the cache and fetch figures improve, per-vertex
// streams follow the vertex reordering, LOD levels are valid, the job system gives the same result, and the importer runs it.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Jobs/JobSystem.h"
#include "Render/GLTFImport.h"
#include "Render/MeshOptimize.h"
#include "Render/ModelShowcase.h"
#include "Render/StressScene.h"

namespace
{
	using PositionTriangle = std::array<std::array<f32, 3>, 3>;

	// The set of triangles as sorted position triples: independent of vertex numbering and triangle order.
	std::multiset<PositionTriangle> TriangleSet(const render::MeshGeometry& mesh)
	{
		std::multiset<PositionTriangle> triangles;

		for (size_t i = 0; i + 2 < mesh.m_Indices.size(); i += 3)
		{
			PositionTriangle triangle;

			for (size_t corner = 0; corner < 3; ++corner)
			{
				const render::Vertex& vertex = mesh.m_Vertices[mesh.m_Indices[i + corner]];
				triangle[corner] = { vertex.m_Position[0], vertex.m_Position[1], vertex.m_Position[2] };
			}

			// Rotate so the smallest corner comes first: a triangle keeps its winding, only the starting corner is free.
			std::rotate(triangle.begin(), std::min_element(triangle.begin(), triangle.end()), triangle.end());

			triangles.insert(triangle);
		}

		return triangles;
	}

	// A sphere whose triangles and vertices are in a deliberately bad (shuffled, deterministic) order: what a file exported
	// without
	// optimisation looks like.
	render::ModelPrimitive MakeShuffledSphere(u32 detail)
	{
		render::ModelPrimitive primitive;
		primitive.m_Mesh = render::MakeMesh(render::MeshShape::SPHERE, detail);
		render::MeshGeometry& mesh = primitive.m_Mesh;
		u32 state = 2463534242u;
		const auto next = [&]()
		{
			state ^= state << 13;
			state ^= state >> 17;
			state ^= state << 5;

			return state;
		};

		const size_t vertexCount = mesh.m_Vertices.size();
		std::vector<u32> permutation(vertexCount);

		for (u32 i = 0; i < vertexCount; ++i)
		{
			permutation[i] = i;
		}

		for (size_t i = vertexCount - 1; i > 0; --i)
		{
			std::swap(permutation[i], permutation[next() % (i + 1)]);
		}

		std::vector<render::Vertex> shuffled(vertexCount);

		for (size_t i = 0; i < vertexCount; ++i)
		{
			shuffled[permutation[i]] = mesh.m_Vertices[i];
		}

		for (u32& index : mesh.m_Indices)
		{
			index = permutation[index];
		}

		mesh.m_Vertices.swap(shuffled);
		const size_t triangleCount = mesh.m_Indices.size() / 3;

		for (size_t i = triangleCount - 1; i > 0; --i)
		{
			const size_t other = next() % (i + 1);

			for (size_t corner = 0; corner < 3; ++corner)
			{
				std::swap(mesh.m_Indices[i * 3 + corner], mesh.m_Indices[other * 3 + corner]);
			}
		}

		// A second UV stream that depends only on the position, so a wrong reordering of it is visible.
		for (const render::Vertex& vertex : mesh.m_Vertices)
		{
			primitive.m_SecondUv.push_back(vertex.m_Position[0] * 0.5f + 0.5f);
			primitive.m_SecondUv.push_back(vertex.m_Position[1] * 0.25f);
		}

		return primitive;
	}
} // namespace

TEST_CASE("OptimizationKeepsTheTrianglesAndImprovesCacheAndFetch")
{
	render::ModelPrimitive primitive = MakeShuffledSphere(4);
	const std::multiset<PositionTriangle> before = TriangleSet(primitive.m_Mesh);
	const render::MeshQuality qualityBefore = render::AnalyzeMeshQuality(primitive.m_Mesh);
	render::OptimizePrimitive(primitive, {});
	const render::MeshQuality qualityAfter = render::AnalyzeMeshQuality(primitive.m_Mesh);
	CHECK(TriangleSet(primitive.m_Mesh) == before); // same triangles, same winding
	// shuffled meshes sit near 3, optimised ones near 0.6
	CHECK(qualityAfter.m_AverageCacheMissRatio < qualityBefore.m_AverageCacheMissRatio * 0.5f);
	CHECK(qualityAfter.m_Overfetch <= qualityBefore.m_Overfetch);
	CHECK(qualityAfter.m_VertexCount <= qualityBefore.m_VertexCount);
	std::printf
	(
		"shuffled sphere, %u triangles: ACMR %.3f -> %.3f, overfetch %.3f -> %.3f\n",
		qualityBefore.m_IndexCount / 3,
		qualityBefore.m_AverageCacheMissRatio,
		qualityAfter.m_AverageCacheMissRatio,
		qualityBefore.m_Overfetch,
		qualityAfter.m_Overfetch
	);
}

TEST_CASE("SecondUvStreamFollowsTheVertexReordering")
{
	render::ModelPrimitive primitive = MakeShuffledSphere(3);
	render::OptimizePrimitive(primitive, {});
	REQUIRE(primitive.m_SecondUv.size() == primitive.m_Mesh.m_Vertices.size() * 2);
	bool isConsistent = true;

	for (size_t i = 0; i < primitive.m_Mesh.m_Vertices.size(); ++i)
	{
		const render::Vertex& vertex = primitive.m_Mesh.m_Vertices[i];
		isConsistent = isConsistent &&
			std::fabs(primitive.m_SecondUv[i * 2] - (vertex.m_Position[0] * 0.5f + 0.5f)) < 1e-6f &&
			std::fabs(primitive.m_SecondUv[i * 2 + 1] - vertex.m_Position[1] * 0.25f) < 1e-6f;
	}

	CHECK(isConsistent);
}

TEST_CASE("LodLevelsShrinkAndStayValid")
{
	render::ModelPrimitive primitive = MakeShuffledSphere(4);
	render::MeshOptimizeOptions options;
	options.m_LodCount = 3;
	options.m_LodTargetError = 0.2f;
	render::OptimizePrimitive(primitive, options);
	REQUIRE(!primitive.m_Lods.empty());
	u32 previousCount = static_cast<u32>(primitive.m_Mesh.m_Indices.size());
	f32 previousError = 0.0f;

	for (const render::MeshLOD& lod : primitive.m_Lods)
	{
		CHECK((lod.m_IndexCount < previousCount && lod.m_IndexCount % 3 == 0));
		CHECK(lod.m_Error >= previousError);
		REQUIRE(lod.m_FirstIndex + lod.m_IndexCount <= primitive.m_LodIndices.size());

		for (u32 i = 0; i < lod.m_IndexCount; ++i)
		{
			CHECK(primitive.m_LodIndices[lod.m_FirstIndex + i] < primitive.m_Mesh.m_Vertices.size());
		}

		previousCount = lod.m_IndexCount;
		previousError = lod.m_Error;
	}

	std::printf("sphere LODs: %zu indices, levels:", primitive.m_Mesh.m_Indices.size());

	for (const render::MeshLOD& lod : primitive.m_Lods)
	{
		std::printf(" %u (error %.3f)", lod.m_IndexCount, lod.m_Error);
	}

	std::printf("\n");
}

namespace
{
	// The sphere of MakeMesh stored the way SciFiHelmet_1k.glb is: one vertex per triangle corner, each with a tangent
	// of its own (in the packed vertex and in m_Tangents), so no two vertices are equal in every attribute.
	// `indexedVertexCount` receives the vertex count of the indexed sphere.
	render::ModelPrimitive MakeCornerSphere(u32 detail, size_t& indexedVertexCount)
	{
		const render::MeshGeometry indexed = render::MakeMesh(render::MeshShape::SPHERE, detail);
		indexedVertexCount = indexed.m_Vertices.size();
		render::ModelPrimitive primitive;

		for (const u32 index : indexed.m_Indices)
		{
			const u32 corner = static_cast<u32>(primitive.m_Mesh.m_Vertices.size());
			// the texture is mirrored between the halves of the sphere, so all corners of a triangle have one bitangent sign
			const u32 firstIndex = indexed.m_Indices[corner - corner % 3];
			const bool isMirrored = indexed.m_Vertices[firstIndex].m_Position[0] < 0.0f;
			render::Vertex vertex = indexed.m_Vertices[index];
			const f32 tangent[render::MODEL_TANGENT_FLOATS] =
			{
				static_cast<f32>(corner % 3) - 1.0f,
				static_cast<f32>(corner % 5) * 0.25f,
				1.0f,
				isMirrored ? -1.0f : 1.0f,
			};

			render::PackTangent(tangent, vertex.m_Tangent);
			primitive.m_Mesh.m_Indices.push_back(corner);
			primitive.m_Mesh.m_Vertices.push_back(vertex);
			primitive.m_Tangents.insert(primitive.m_Tangents.end(), tangent, tangent + render::MODEL_TANGENT_FLOATS);
		}

		return primitive;
	}

	constexpr u32 SEAM_GRID_CELLS = 8; // per side; the seam is the middle column of vertices

	// A flat square whose left half uses the texture of the right half mirrored: the vertices of the middle column are there
	// twice, equal in position, normal and UV, with opposite tangents.
	render::ModelPrimitive MakeMirroredSquare()
	{
		render::ModelPrimitive primitive;

		for (u32 half = 0; half < 2; ++half)
		{
			const f32 side = half == 0 ? 1.0f : -1.0f;
			const u32 columns = SEAM_GRID_CELLS / 2 + 1;
			const u32 rows = SEAM_GRID_CELLS + 1;
			const u32 first = static_cast<u32>(primitive.m_Mesh.m_Vertices.size());

			for (u32 i = 0; i < rows * columns; ++i)
			{
				const f32 u = static_cast<f32>(i % columns) / static_cast<f32>(columns - 1);
				const f32 v = static_cast<f32>(i / columns) / static_cast<f32>(rows - 1);
				const f32 tangent[render::MODEL_TANGENT_FLOATS] = { side, 0.0f, 0.0f, side };
				render::Vertex vertex =
				{
					.m_Position =
					{
						side * u + 0.0f,
						v,
						0.0f,
					}, // + 0: no -0 on the seam, the vertices are compared by their bytes
					.m_Normal = { 0.0f, 0.0f, 1.0f },
					.m_Uv = { u, v },
				};

				render::PackTangent(tangent, vertex.m_Tangent);
				primitive.m_Mesh.m_Vertices.push_back(vertex);
				primitive.m_Tangents.insert(primitive.m_Tangents.end(), tangent, tangent + render::MODEL_TANGENT_FLOATS);
			}

			for (u32 cell = 0; cell < SEAM_GRID_CELLS * (columns - 1); ++cell)
			{
				const u32 corner = first + cell / (columns - 1) * columns + cell % (columns - 1);
				const u32 right = corner + 1;
				const u32 above = corner + columns;
				const u32 aboveRight = above + 1;
				const std::array<u32, 6> turned = { corner, right, aboveRight, corner, aboveRight, above };
				const std::array<u32, 6> mirrored = { corner, aboveRight, right, corner, above, aboveRight };
				const std::array<u32, 6>& indices = half == 0 ? turned : mirrored;
				primitive.m_Mesh.m_Indices.insert(primitive.m_Mesh.m_Indices.end(), indices.begin(), indices.end());
			}
		}

		return primitive;
	}
} // namespace

// A normal map is read through the tangent frame: a corner that takes the frame of the other side of the seam turns the
// relief of its triangle inside out.
TEST_CASE("ALevelOfDetailKeepsTheTangentSideAtAMirrorSeam")
{
	render::ModelPrimitive primitive = MakeMirroredSquare();
	render::MeshOptimizeOptions options;
	options.m_LodCount = 2;
	options.m_LodTargetError = 0.5f;
	render::OptimizePrimitive(primitive, options);
	REQUIRE(!primitive.m_Lods.empty());

	const auto signOf = [&](u32 index)
	{
		return primitive.m_Tangents[static_cast<size_t>(index) * render::MODEL_TANGENT_FLOATS + 3];
	};

	u32 mixedCount = 0;

	for (size_t i = 0; i + 2 < primitive.m_LodIndices.size(); i += 3)
	{
		const f32 first = signOf(primitive.m_LodIndices[i]);
		const f32 second = signOf(primitive.m_LodIndices[i + 1]);
		const f32 third = signOf(primitive.m_LodIndices[i + 2]);
		mixedCount += first != second || first != third ? 1 : 0;
	}

	CHECK(mixedCount == 0);
}

// The showcase builds the levels of a model that comes without them.
TEST_CASE("AShowcaseLevelKeepsTheTangentSideAtAMirrorSeam")
{
	render::ModelAsset model = render::MakeMaterialGridModel(1, 1);
	REQUIRE(model.m_Instances.size() == 1);
	model.m_Primitives[model.m_Instances[0].m_Primitive] = MakeMirroredSquare();
	render::StressScene scene;
	REQUIRE(render::CreateModelShowcase(scene, { &model }, { .m_InstanceCount = 1, .m_MaterialVariantCount = 1 }, 1.0f));
	const render::MeshRecord& mesh = scene.m_Meshes.m_Pool.m_Items[scene.m_Instances.m_Mesh[0]];
	REQUIRE(mesh.m_LodCount > 0);

	const auto signOf = [&](u32 index)
	{
		return scene.m_Meshes.m_Vertices[static_cast<size_t>(mesh.m_BaseVertex) + scene.m_Meshes.m_Indices[index]].m_Tangent[3];
	};

	const u32 firstIndex = mesh.m_FirstIndex + mesh.m_IndexCount;
	const u32 lastIndex = mesh.m_FirstIndex + mesh.m_TotalIndexCount;
	u32 mixedCount = 0;

	for (u32 i = firstIndex; i + 2 < lastIndex; i += 3)
	{
		mixedCount += signOf(i) != signOf(i + 1) || signOf(i) != signOf(i + 2) ? 1 : 0;
	}

	CHECK(mixedCount == 0);
	render::DestroyStressScene(scene);
}

TEST_CASE("CornerMeshWithTangentsPerCornerGetsLevelsOfDetail")
{
	size_t indexedVertexCount = 0;
	render::ModelPrimitive primitive = MakeCornerSphere(4, indexedVertexCount);
	const size_t cornerCount = primitive.m_Mesh.m_Indices.size();
	REQUIRE(primitive.m_Mesh.m_Vertices.size() == cornerCount);
	REQUIRE(indexedVertexCount * 3 < cornerCount); // the indexed sphere shares its vertices
	const std::multiset<PositionTriangle> before = TriangleSet(primitive.m_Mesh);
	render::MeshOptimizeOptions options;
	options.m_LodCount = 3;
	options.m_LodTargetError = 0.2f;
	render::OptimizePrimitive(primitive, options);
	// the full mesh keeps every corner and triangle
	CHECK(primitive.m_Mesh.m_Vertices.size() == cornerCount);
	CHECK(TriangleSet(primitive.m_Mesh) == before);
	// without the shared simplification indices every corner would be its own vertex and no level would be made
	REQUIRE(!primitive.m_Lods.empty());
	CHECK(primitive.m_Lods[0].m_IndexCount * 2 <= cornerCount); // the first level aims at half the triangles

	for (const render::MeshLOD& lod : primitive.m_Lods)
	{
		REQUIRE(lod.m_FirstIndex + lod.m_IndexCount <= primitive.m_LodIndices.size());

		for (u32 i = 0; i < lod.m_IndexCount; ++i)
		{
			CHECK(primitive.m_LodIndices[lod.m_FirstIndex + i] < primitive.m_Mesh.m_Vertices.size());
		}
	}

	std::printf("corner sphere LODs: %zu indices, levels:", cornerCount);

	for (const render::MeshLOD& lod : primitive.m_Lods)
	{
		std::printf(" %u", lod.m_IndexCount);
	}

	std::printf("\n");
}

TEST_CASE("TheLODTargetIsBelowTheIndexCountOrZero")
{
	// meshopt_simplify refuses a target above the index count (an assert in Debug builds); this checks the rule in every build.
	constexpr f32 RATIO = 0.5f;
	constexpr size_t MIN_TARGET = 12;

	for (size_t triangleCount = 0; triangleCount <= 4; ++triangleCount)
	{
		CHECK(render::LODTargetIndexCount(triangleCount * 3, RATIO) == 0);
	}

	CHECK(render::LODTargetIndexCount(15, RATIO) == MIN_TARGET); // five triangles: the minimum is below the count
	CHECK(render::LODTargetIndexCount(300, RATIO) == 150);
	CHECK(render::LODTargetIndexCount(301, RATIO) == 150); // whole triangles
	CHECK(render::LODTargetIndexCount(300, 1.0f) == 0); // a ratio of one asks for no reduction
	CHECK(render::LODTargetIndexCount(300, 2.0f) == 0);

	// A ratio outside 0..1 or not a number, and a count outside the 32-bit range, give a defined answer in every build (the
	// cast of such a float to a size is undefined without the clamp).
	constexpr f32 NOT_A_NUMBER = std::numeric_limits<f32>::quiet_NaN();
	constexpr f32 INFINITE_RATIO = std::numeric_limits<f32>::infinity();
	constexpr f32 HUGE_RATIO = 1.0e30f;
	constexpr size_t LARGEST_COUNT = std::numeric_limits<size_t>::max();
	CHECK(render::LODTargetIndexCount(300, NOT_A_NUMBER) == MIN_TARGET);
	CHECK(render::LODTargetIndexCount(300, -RATIO) == MIN_TARGET);
	CHECK(render::LODTargetIndexCount(300, -INFINITE_RATIO) == MIN_TARGET);
	CHECK(render::LODTargetIndexCount(300, INFINITE_RATIO) == 0);
	CHECK(render::LODTargetIndexCount(300, HUGE_RATIO) == 0);
	CHECK(render::LODTargetIndexCount(LARGEST_COUNT, RATIO) == 0);
	CHECK(render::LODTargetIndexCount(LARGEST_COUNT, NOT_A_NUMBER) == 0);

	for (size_t indexCount = 0; indexCount <= 600; indexCount += 3)
	{
		const size_t target = render::LODTargetIndexCount(indexCount, RATIO);

		CHECK((target == 0 || target < indexCount));
		CHECK(target % 3 == 0);
	}
}

TEST_CASE("MeshesWithFewerThanFourTrianglesGetNoLevelsAndNoInvalidTarget")
{
	// The first level asks for at least twelve indices (four triangles): above the index count of a mesh with one to three
	// triangles, which meshopt_simplify refuses with an assert (Debug builds; a Release build made no level either way), and
	// equal to the index count of four triangles, which gets no level too. The count of simplification requests is what shows
	// it in a Release build: a too-small mesh must not ask at all.
	const std::array<size_t, 4> triangleCounts = { 1, 2, 3, 4 };

	for (const size_t triangleCount : triangleCounts)
	{
		render::ModelPrimitive primitive;

		// a fan of triangles around vertex 0; neighbouring triangles share their rim vertices
		primitive.m_Mesh.m_Vertices.resize(triangleCount + 2);

		for (size_t i = 0; i < primitive.m_Mesh.m_Vertices.size(); ++i)
		{
			const f32 angle = static_cast<f32>(i) * 0.5f;
			primitive.m_Mesh.m_Vertices[i].m_Position[0] = i == 0 ? 0.0f : std::cos(angle);
			primitive.m_Mesh.m_Vertices[i].m_Position[1] = i == 0 ? 0.0f : std::sin(angle);
			primitive.m_Mesh.m_Vertices[i].m_Normal[2] = 1.0f;
		}

		for (size_t i = 0; i < triangleCount; ++i)
		{
			primitive.m_Mesh.m_Indices.push_back(0);
			primitive.m_Mesh.m_Indices.push_back(static_cast<u32>(i + 1));
			primitive.m_Mesh.m_Indices.push_back(static_cast<u32>(i + 2));
		}

		render::MeshOptimizeOptions options;
		options.m_LodCount = 3;
		const u32 simplifyCallCount = render::OptimizePrimitive(primitive, options);

		CHECK(simplifyCallCount == 0);
		CHECK(primitive.m_Lods.empty());
		CHECK(primitive.m_LodIndices.empty());
		CHECK(primitive.m_Mesh.m_Indices.size() == triangleCount * 3);
	}
}

namespace
{
	// A cube with hard edges and split UVs: every face is its own N x N grid of quads with its own vertices (the normals of two
	// faces that meet at a cube edge differ), the positions of a face are flat, but its normal bends across it like a dome and
	// its UV is stretched (u = s * s) inside a cell of a 3 x 2 atlas of its own. A collapse inside a face then costs nothing in
	// position, so only the normal and UV terms of the error can tell good collapses from bad ones.
	constexpr u32 CUBE_GRID = 8; // quads per face edge; a power of two, so the positions are exact and can be keyed
	constexpr u32 CUBE_FACE_COUNT = 6;
	constexpr u32 CUBE_FACE_VERTICES = (CUBE_GRID + 1) * (CUBE_GRID + 1);
	constexpr f32 DOME_BEND = 0.8f; // how far the normal leans sideways at a face's border (1 = 45 degrees)
	constexpr u32 ATLAS_COLUMNS = 3;
	constexpr u32 ATLAS_ROWS = 2;
	// what a vertex counts for when no triangle of its own face covers it any more (1 - dot of opposite normals is 2; this is
	// the deviation of a normal 90 degrees off)
	constexpr f32 UNCOVERED_DEVIATION = 1.0f;
	constexpr f32 INSIDE_TOLERANCE = 1e-4f; // barycentric slack, so a vertex on the edge of a triangle counts as inside

	struct DomedCube
	{
		render::ModelPrimitive m_Primitive;
		std::vector<u32> m_FaceOfVertex;
		std::vector<std::array<f32, 2>> m_GridOfVertex; // (i, j) of the vertex in its face's grid
	};

	DomedCube MakeDomedCube()
	{
		DomedCube cube;
		render::MeshGeometry& mesh = cube.m_Primitive.m_Mesh;

		for (u32 face = 0; face < CUBE_FACE_COUNT; ++face)
		{
			const u32 axis = face / 2;
			const f32 sign = face % 2 == 0 ? 1.0f : -1.0f;
			// u x v points out of the cube for either sign
			const u32 uAxis = sign > 0.0f ? (axis + 1) % 3 : (axis + 2) % 3;
			const u32 vAxis = sign > 0.0f ? (axis + 2) % 3 : (axis + 1) % 3;
			const u32 base = static_cast<u32>(mesh.m_Vertices.size());

			for (u32 j = 0; j <= CUBE_GRID; ++j)
			{
				for (u32 i = 0; i <= CUBE_GRID; ++i)
				{
					const f32 s = static_cast<f32>(i) / static_cast<f32>(CUBE_GRID);
					const f32 t = static_cast<f32>(j) / static_cast<f32>(CUBE_GRID);
					render::Vertex vertex;
					f32 normal[3] = {};
					vertex.m_Position[axis] = sign;
					vertex.m_Position[uAxis] = 2.0f * s - 1.0f;
					vertex.m_Position[vAxis] = 2.0f * t - 1.0f;
					normal[axis] = sign;
					normal[uAxis] = DOME_BEND * (2.0f * s - 1.0f);
					normal[vAxis] = DOME_BEND * (2.0f * t - 1.0f);
					const f32 length = std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);

					for (u32 component = 0; component < 3; ++component)
					{
						vertex.m_Normal[component] = normal[component] / length;
					}

					vertex.m_Uv[0] = (static_cast<f32>(face % ATLAS_COLUMNS) + s * s) / static_cast<f32>(ATLAS_COLUMNS);
					vertex.m_Uv[1] = (static_cast<f32>(face / ATLAS_COLUMNS) + t) / static_cast<f32>(ATLAS_ROWS);
					mesh.m_Vertices.push_back(vertex);
					cube.m_FaceOfVertex.push_back(face);
					cube.m_GridOfVertex.push_back({ static_cast<f32>(i), static_cast<f32>(j) });
				}
			}

			for (u32 j = 0; j < CUBE_GRID; ++j)
			{
				for (u32 i = 0; i < CUBE_GRID; ++i)
				{
					const u32 a = base + j * (CUBE_GRID + 1) + i;
					const u32 b = a + 1;
					const u32 c = b + CUBE_GRID + 1;
					const u32 d = a + CUBE_GRID + 1;
					const u32 quad[6] = { a, b, c, a, c, d };
					mesh.m_Indices.insert(mesh.m_Indices.end(), quad, quad + 6);
				}
			}
		}

		render::ComputeBoundingSphere(mesh);

		return cube;
	}

	using GridPoint = std::array<i32, 3>;

	GridPoint GridPointOf(const render::Vertex& vertex)
	{
		GridPoint point;

		for (u32 component = 0; component < 3; ++component)
		{
			// positions run from -1 to 1 in steps of 2 / CUBE_GRID
			point[component] =
				static_cast<i32>(std::lround((vertex.m_Position[component] + 1.0f) * 0.5f * static_cast<f32>(CUBE_GRID)));
		}

		return point;
	}

	// Edges that exactly one triangle uses, with vertices that sit at the same position counted as one (the cube is closed,
	// so a correct level has none, whatever seams it keeps).
	u32 CountOpenEdges(const render::MeshGeometry& mesh, const u32* indices, size_t indexCount)
	{
		std::map<std::array<GridPoint, 2>, u32> uses;

		for (size_t i = 0; i + 2 < indexCount; i += 3)
		{
			for (size_t corner = 0; corner < 3; ++corner)
			{
				GridPoint from = GridPointOf(mesh.m_Vertices[indices[i + corner]]);
				GridPoint to = GridPointOf(mesh.m_Vertices[indices[i + (corner + 1) % 3]]);

				if (to < from)
				{
					std::swap(from, to);
				}

				++uses[{ from, to }];
			}
		}

		u32 openEdges = 0;

		for (const auto& use : uses)
		{
			openEdges += use.second == 1 ? 1u : 0u;
		}

		return openEdges;
	}

	// Mean over all vertices of the full cube of 1 - dot(own normal, the normal a level's triangle gives at the vertex): the
	// triangle is the one of the level on the vertex's own face that covers its place in the face grid, and gives the normal
	// as the normalised blend of its three corner normals. A vertex the level still has is its own corner (0); one it
	// dropped shows how far the blend is from the normal that was there. A vertex no triangle of its face covers counts
	// UNCOVERED_DEVIATION.
	f32 MeanNormalDeviation(const DomedCube& cube, const u32* levelIndices, size_t levelIndexCount)
	{
		const std::vector<render::Vertex>& vertices = cube.m_Primitive.m_Mesh.m_Vertices;
		f64 sum = 0.0;

		for (size_t v = 0; v < vertices.size(); ++v)
		{
			const f32 pointI = cube.m_GridOfVertex[v][0];
			const f32 pointJ = cube.m_GridOfVertex[v][1];
			f32 deviation = UNCOVERED_DEVIATION;

			for (size_t t = 0; t + 2 < levelIndexCount; t += 3)
			{
				const u32 a = levelIndices[t];
				const u32 b = levelIndices[t + 1];
				const u32 c = levelIndices[t + 2];
				const bool isOnFace = cube.m_FaceOfVertex[a] == cube.m_FaceOfVertex[v] &&
					cube.m_FaceOfVertex[b] == cube.m_FaceOfVertex[v] && cube.m_FaceOfVertex[c] == cube.m_FaceOfVertex[v];

				if (!isOnFace)
				{
					continue;
				}

				const f32 ai = cube.m_GridOfVertex[a][0];
				const f32 aj = cube.m_GridOfVertex[a][1];
				const f32 bi = cube.m_GridOfVertex[b][0];
				const f32 bj = cube.m_GridOfVertex[b][1];
				const f32 ci = cube.m_GridOfVertex[c][0];
				const f32 cj = cube.m_GridOfVertex[c][1];
				const f32 denominator = (bj - cj) * (ai - ci) + (ci - bi) * (aj - cj);

				if (std::fabs(denominator) < 1e-6f)
				{
					continue; // a sliver without area covers nothing
				}

				const f32 weightA = ((bj - cj) * (pointI - ci) + (ci - bi) * (pointJ - cj)) / denominator;
				const f32 weightB = ((cj - aj) * (pointI - ci) + (ai - ci) * (pointJ - cj)) / denominator;
				const f32 weightC = 1.0f - weightA - weightB;
				const bool isInside =
					weightA >= -INSIDE_TOLERANCE && weightB >= -INSIDE_TOLERANCE && weightC >= -INSIDE_TOLERANCE;

				if (!isInside)
				{
					continue;
				}

				f32 blend[3] = {};

				for (u32 component = 0; component < 3; ++component)
				{
					blend[component] = weightA * vertices[a].m_Normal[component] +
						weightB * vertices[b].m_Normal[component] +
						weightC * vertices[c].m_Normal[component];
				}

				const f32 length = std::sqrt(blend[0] * blend[0] + blend[1] * blend[1] + blend[2] * blend[2]);
				f32 dot = 0.0f;

				for (u32 component = 0; component < 3; ++component)
				{
					dot += blend[component] * vertices[v].m_Normal[component];
				}

				deviation = 1.0f - dot / std::max(length, 1e-6f);

				break;
			}

			sum += deviation;
		}

		return static_cast<f32>(sum / static_cast<f64>(vertices.size()));
	}

	struct FirstLevel
	{
		u32 m_IndexCount = 0;
		f32 m_Deviation = 0.0f;
		u32 m_OpenEdges = 0;
	};

	// Builds one level (half the indices) of the cube. The vertex order is kept (no cache or fetch pass) so the cube's own
	// face and grid tables stay valid, and the error limit is wide open so the target of half the indices alone decides how
	// far the simplifier goes.
	// Far above any error of the cube, whatever the attribute weights make of it, so neither call stops early at the limit.
	constexpr f32 LEVEL_ERROR_LIMIT_WIDE_OPEN = 1000.0f;
	// The two calls are compared at about the same cost: the attribute-aware level may keep this much more of the indices.
	constexpr u32 SAME_COST_TOLERANCE_PERCENT = 10;

	FirstLevel BuildFirstLevel(const DomedCube& cube, bool isAttributeAware)
	{
		render::ModelPrimitive primitive = cube.m_Primitive;
		render::MeshOptimizeOptions options;
		options.m_IsCacheOptimized = false;
		options.m_IsFetchOptimized = false;
		options.m_LodCount = 1;
		options.m_LodTargetError = LEVEL_ERROR_LIMIT_WIDE_OPEN;
		options.m_IsLodAttributeAware = isAttributeAware;
		render::OptimizePrimitive(primitive, options);
		REQUIRE(primitive.m_Lods.size() == 1);
		const render::MeshLOD& lod = primitive.m_Lods[0];
		REQUIRE(lod.m_FirstIndex + lod.m_IndexCount <= primitive.m_LodIndices.size());
		const u32* indices = primitive.m_LodIndices.data() + lod.m_FirstIndex;

		return
		{
			.m_IndexCount = lod.m_IndexCount,
			.m_Deviation = MeanNormalDeviation(cube, indices, lod.m_IndexCount),
			.m_OpenEdges = CountOpenEdges(primitive.m_Mesh, indices, lod.m_IndexCount),
		};
	}
} // namespace

TEST_CASE("AttributeAwareLevelKeepsTheNormalFieldCloserAndOpensNoEdges")
{
	CHECK(render::MeshOptimizeOptions{}.m_IsLodAttributeAware); // the default
	const DomedCube cube = MakeDomedCube();
	const render::MeshGeometry& mesh = cube.m_Primitive.m_Mesh;
	REQUIRE(mesh.m_Vertices.size() == CUBE_FACE_COUNT * CUBE_FACE_VERTICES);
	const u32 openEdgesBefore = CountOpenEdges(mesh, mesh.m_Indices.data(), mesh.m_Indices.size());
	CHECK(openEdgesBefore == 0); // the cube is closed
	CHECK(MeanNormalDeviation(cube, mesh.m_Indices.data(), mesh.m_Indices.size()) < 1e-5f);

	const FirstLevel attributeAware = BuildFirstLevel(cube, true);
	const FirstLevel positionOnly = BuildFirstLevel(cube, false);
	CHECK(attributeAware.m_IndexCount < mesh.m_Indices.size());
	CHECK(positionOnly.m_IndexCount < mesh.m_Indices.size());
	CHECK(attributeAware.m_OpenEdges == openEdgesBefore); // no new open edge
	// the quality comparison below only counts at about the same cost (a call that stopped early would keep more triangles)
	const u32 sameCostLimit = positionOnly.m_IndexCount + positionOnly.m_IndexCount * SAME_COST_TOLERANCE_PERCENT / 100;
	CHECK(attributeAware.m_IndexCount <= sameCostLimit);
	// Not larger would do for the picture; smaller is what the attribute term is for, and what tells it from the position-only
	// call (which has the same deviation if the option were ignored).
	CHECK(attributeAware.m_Deviation < positionOnly.m_Deviation);

	std::printf
	(
		"domed cube level 1: %zu -> %u (aware) / %u (position only) indices, normal deviation %.5f vs %.5f, "
		"open edges %u -> %u / %u\n",
		mesh.m_Indices.size(),
		attributeAware.m_IndexCount,
		positionOnly.m_IndexCount,
		attributeAware.m_Deviation,
		positionOnly.m_Deviation,
		openEdgesBefore,
		attributeAware.m_OpenEdges,
		positionOnly.m_OpenEdges
	);
}

namespace
{
	constexpr f32 BUMP_HEIGHT = 0.02f; // of the sphere's radius
	constexpr f32 BUMP_FREQUENCY = 12.0f; // radians per unit of length along each axis

	// A unit sphere with low bumps all over and the exact normals of its surface: like a detailed model, the normals turn much
	// more than the surface moves.
	render::ModelPrimitive MakeBumpySphere(u32 detail)
	{
		render::ModelPrimitive primitive;
		primitive.m_Mesh = render::MakeMesh(render::MeshShape::SPHERE, detail);

		for (render::Vertex& vertex : primitive.m_Mesh.m_Vertices)
		{
			f32 direction[3] = {};
			f32 sines[3] = {};
			f32 cosines[3] = {};

			for (u32 axis = 0; axis < 3; ++axis)
			{
				direction[axis] = vertex.m_Normal[axis]; // on a sphere the normal is the direction from the centre
				sines[axis] = std::sin(BUMP_FREQUENCY * direction[axis]);
				cosines[axis] = std::cos(BUMP_FREQUENCY * direction[axis]);
			}

			const f32 radius = 1.0f + BUMP_HEIGHT * sines[0] * sines[1] * sines[2];
			f32 gradient[3] = {};
			f32 gradientAlongDirection = 0.0f;

			for (u32 axis = 0; axis < 3; ++axis)
			{
				const f32 otherSines = sines[(axis + 1) % 3] * sines[(axis + 2) % 3];
				gradient[axis] = BUMP_HEIGHT * BUMP_FREQUENCY * cosines[axis] * otherSines;
				gradientAlongDirection += gradient[axis] * direction[axis];
			}

			// the normal of the surface radius(direction) * direction
			f32 normal[3] = {};
			f32 squaredLength = 0.0f;

			for (u32 axis = 0; axis < 3; ++axis)
			{
				normal[axis] = radius * direction[axis] - (gradient[axis] - gradientAlongDirection * direction[axis]);
				squaredLength += normal[axis] * normal[axis];
			}

			for (u32 axis = 0; axis < 3; ++axis)
			{
				vertex.m_Position[axis] = radius * direction[axis];
				vertex.m_Normal[axis] = normal[axis] / std::sqrt(squaredLength);
			}
		}

		render::ComputeBoundingSphere(primitive.m_Mesh);

		return primitive;
	}
} // namespace

TEST_CASE("TheNormalAndUvOfALevelDoNotMakeTheViewerDrawAFinerOne")
{
	// SelectLOD draws a level while its error stays under one pixel, so an error that is mostly normal and UV keeps the full
	// mesh on the screen far too long: the error with attributes may be only a little above the one of the position alone.
	constexpr u32 SPHERE_DETAIL = 4;
	constexpr f32 MAXIMUM_ERROR_RATIO = 1.5f;
	constexpr u32 LEVEL_COUNT = 3;
	render::ModelPrimitive attributeAware = MakeBumpySphere(SPHERE_DETAIL);
	render::ModelPrimitive positionOnly = attributeAware;
	render::MeshOptimizeOptions options;
	options.m_LodCount = LEVEL_COUNT;
	options.m_LodTargetError = LEVEL_ERROR_LIMIT_WIDE_OPEN;
	render::OptimizePrimitive(attributeAware, options);
	options.m_IsLodAttributeAware = false;
	render::OptimizePrimitive(positionOnly, options);

	REQUIRE(attributeAware.m_Lods.size() == LEVEL_COUNT);
	REQUIRE(positionOnly.m_Lods.size() == LEVEL_COUNT);

	for (u32 level = 0; level < LEVEL_COUNT; ++level)
	{
		CAPTURE(level);
		CHECK(attributeAware.m_Lods[level].m_Error <= positionOnly.m_Lods[level].m_Error * MAXIMUM_ERROR_RATIO);
	}
}

TEST_CASE("OptimizingAgainWithoutLevelsDropsTheOldOnes")
{
	render::ModelPrimitive primitive = MakeShuffledSphere(4);
	render::MeshOptimizeOptions options;
	options.m_LodCount = 3;
	options.m_LodTargetError = 0.2f;
	render::OptimizePrimitive(primitive, options);
	REQUIRE(!primitive.m_Lods.empty());
	options.m_LodCount = 0;
	render::OptimizePrimitive(primitive, options);
	CHECK(primitive.m_Lods.empty());
	CHECK(primitive.m_LodIndices.empty());
}

TEST_CASE("SelectLodUsesTheCoarsestLevelUnderThePixelError")
{
	render::ModelPrimitive primitive;
	primitive.m_Lods =
	{
		{
			.m_FirstIndex = 0,
			.m_IndexCount = 300,
			.m_Error = 0.01f,
		},
		{
			.m_FirstIndex = 300,
			.m_IndexCount = 150,
			.m_Error = 0.05f,
		},
		{
			.m_FirstIndex = 450,
			.m_IndexCount = 60,
			.m_Error = 0.2f,
		},
	};

	const f32 pixelsPerUnit = 1000.0f; // a 1080-line view with a 55 degree field of view
	// near: even the first level shows an error of 10 pixels
	CHECK(render::SelectLOD(primitive, 1.0f, 1.0f, pixelsPerUnit) == 0);
	// 0.01 * 1000 / 12 = 0.8 px, 0.05 -> 4 px
	CHECK(render::SelectLOD(primitive, 1.0f, 12.0f, pixelsPerUnit) == 1);

	CHECK(render::SelectLOD(primitive, 1.0f, 60.0f, pixelsPerUnit) == 2);
	CHECK(render::SelectLOD(primitive, 1.0f, 1000.0f, pixelsPerUnit) == 3); // far: the coarsest
	// Scaling the object up increases projected error and selects a finer level.
	CHECK(render::SelectLOD(primitive, 4.0f, 60.0f, pixelsPerUnit) == 1);

	render::ModelPrimitive none;
	CHECK(render::SelectLOD(none, 1.0f, 100.0f, pixelsPerUnit) == 0);
}

TEST_CASE("ModelOptimizationGivesTheSameResultWithAndWithoutJobs")
{
	const auto makeModel = []()
	{
		render::ModelAsset model;

		for (u32 detail = 1; detail <= 5; ++detail)
		{
			model.m_Primitives.push_back(MakeShuffledSphere(detail));
		}

		return model;
	};

	render::ModelAsset serial = makeModel();
	render::ModelAsset parallel = makeModel();
	render::MeshOptimizeOptions options;
	options.m_LodCount = 2;
	options.m_LodTargetError = 0.2f;
	jobs::JobSystem jobSystem({ .m_WorkerThreadCount = 3 });
	const render::OptimizeReport serialReport = render::OptimizeModel(serial, options, nullptr);
	const render::OptimizeReport parallelReport = render::OptimizeModel(parallel, options, &jobSystem);
	REQUIRE(serial.m_Primitives.size() == parallel.m_Primitives.size());

	for (size_t i = 0; i < serial.m_Primitives.size(); ++i)
	{
		CHECK(serial.m_Primitives[i].m_Mesh.m_Indices == parallel.m_Primitives[i].m_Mesh.m_Indices);
		CHECK(serial.m_Primitives[i].m_LodIndices == parallel.m_Primitives[i].m_LodIndices);
		CHECK(serial.m_Primitives[i].m_SecondUv == parallel.m_Primitives[i].m_SecondUv);
	}

	CHECK(serialReport.m_After.m_AverageCacheMissRatio == parallelReport.m_After.m_AverageCacheMissRatio);

	CHECK
	(
		(serialReport.m_Before.m_AverageCacheMissRatio > serialReport.m_After.m_AverageCacheMissRatio &&
		 serialReport.m_LodLevelCount > 0)
	);
}

namespace
{
	std::string Base64(const std::vector<u8>& bytes)
	{
		static const char ALPHABET[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		std::string text;

		for (size_t i = 0; i < bytes.size(); i += 3)
		{
			const u32 chunk = (static_cast<u32>(bytes[i]) << 16) |
				(i + 1 < bytes.size() ? static_cast<u32>(bytes[i + 1]) << 8 : 0u) |
				(i + 2 < bytes.size() ? static_cast<u32>(bytes[i + 2]) : 0u);

			text += ALPHABET[(chunk >> 18) & 63];
			text += ALPHABET[(chunk >> 12) & 63];
			text += i + 1 < bytes.size() ? ALPHABET[(chunk >> 6) & 63] : '=';
			text += i + 2 < bytes.size() ? ALPHABET[chunk & 63] : '=';
		}

		return text;
	}
} // namespace

TEST_CASE("ImporterOptimizesMeshesUnlessAskedNot")
{
	// Two triangles forming a quad, with the vertices listed in the order of last use: indices 0 1 2, 2 1 3.
	const f32 positions[12] = { 1, 1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0 };
	const u16 indices[6] = { 0, 1, 2, 2, 1, 3 };
	std::vector<u8> buffer(60);
	std::memcpy(buffer.data(), positions, 48);
	std::memcpy(buffer.data() + 48, indices, 12);
	const std::string quad = std::string(R"({
      "asset": { "version": "2.0" }, "scene": 0, "scenes": [ { "nodes": [ 0 ] } ], "nodes": [ { "mesh": 0 } ],
      "meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1 } ] } ],
      "buffers": [ { "byteLength": 60, "uri": "data:application/octet-stream;base64,)") +
		Base64(buffer) + R"(" } ],
      "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 48 }, { "buffer": 0, "byteOffset": 48, "byteLength": 12 }
	      ],
      "accessors": [
        { "bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
        { "bufferView": 1, "componentType": 5123, "count": 6, "type": "SCALAR" } ] })";
	render::ModelAsset optimized;
	render::ModelAsset plain;
	render::GLTFReport optimizedReport;
	render::GLTFReport plainReport;
	const u8* bytes = reinterpret_cast<const u8*>(quad.data());
	REQUIRE(render::ImportGLTFMemory(bytes, quad.size(), "", optimized, optimizedReport));
	REQUIRE(render::ImportGLTFMemory(bytes, quad.size(), "", plain, plainReport, { .m_IsMeshOptimized = false }));

	CHECK(TriangleSet(optimized.m_Primitives[0].m_Mesh) == TriangleSet(plain.m_Primitives[0].m_Mesh));

	CHECK(optimizedReport.m_MeshOptimization.m_PrimitiveCount == 1);
	CHECK(plainReport.m_MeshOptimization.m_PrimitiveCount == 0); // not run
}

TEST_CASE("AnInfiniteVertexDoesNotMoveTheBoundingSphere")
{
	// one broken vertex of an exporter: the rest of the mesh still has to be in view
	render::MeshGeometry mesh = render::MakeMesh(render::MeshShape::CUBE);
	const core::Sphere expected = mesh.m_BoundingSphere;
	render::Vertex broken = mesh.m_Vertices[0];
	broken.m_Position[0] = std::numeric_limits<f32>::infinity();
	mesh.m_Vertices.push_back(broken);
	render::ComputeBoundingSphere(mesh);
	CHECK(mesh.m_BoundingSphere.m_Center.x == expected.m_Center.x);
	CHECK(mesh.m_BoundingSphere.m_Center.y == expected.m_Center.y);
	CHECK(mesh.m_BoundingSphere.m_Center.z == expected.m_Center.z);
	CHECK(mesh.m_BoundingSphere.m_Radius == expected.m_Radius);
}
