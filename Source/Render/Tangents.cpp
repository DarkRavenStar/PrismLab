// Source/Render/Tangents.cpp

#include "Tangents.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>

#include "meshoptimizer.h"
#include "mikktspace.h"

namespace
{

	constexpr int TRIANGLE_VERTEX_COUNT = 3;

	struct TangentJob
	{
		const render::ModelPrimitive* m_Primitive = nullptr;
		u32 m_UvSet = 0;
		std::vector<f32> m_CornerTangents;  // four floats per index slot (face * 3 + corner)
	};

	const render::Vertex& CornerVertex(const TangentJob& job, int face, int corner)
	{
		const render::MeshGeometry& mesh = job.m_Primitive->m_Mesh;

		return mesh.m_Vertices[mesh.m_Indices[static_cast<size_t>(face) * 3 + static_cast<size_t>(corner)]];
	}

	int GetFaceCount(const SMikkTSpaceContext* context)
	{
		const TangentJob* job = static_cast<const TangentJob*>(context->m_pUserData);

		const std::vector<u32>& indices = job->m_Primitive->m_Mesh.m_Indices;

		return static_cast<int>(indices.size() / 3);
	}

	int GetVerticesOfFace(const SMikkTSpaceContext*, const int)
	{
		return TRIANGLE_VERTEX_COUNT;
	}

	void GetPosition(const SMikkTSpaceContext* context, float out[], const int face, const int corner)
	{
		const render::Vertex& vertex = CornerVertex(*static_cast<const TangentJob*>(context->m_pUserData), face, corner);

		std::memcpy(out, vertex.m_Position, 3 * sizeof(f32));
	}

	void GetNormal(const SMikkTSpaceContext* context, float out[], const int face, const int corner)
	{
		const render::Vertex& vertex = CornerVertex(*static_cast<const TangentJob*>(context->m_pUserData), face, corner);

		std::memcpy(out, vertex.m_Normal, 3 * sizeof(f32));
	}

	void GetTexCoord(const SMikkTSpaceContext* context, float out[], const int face, const int corner)
	{
		const TangentJob& job = *static_cast<const TangentJob*>(context->m_pUserData);

		if (job.m_UvSet == 0)
		{
			std::memcpy(out, CornerVertex(job, face, corner).m_Uv, 2 * sizeof(f32));
		}
		else
		{
			const render::MeshGeometry& mesh = job.m_Primitive->m_Mesh;
			const u32 vertexIndex = mesh.m_Indices[static_cast<size_t>(face) * 3 + static_cast<size_t>(corner)];
			std::memcpy(out, &job.m_Primitive->m_SecondUv[static_cast<size_t>(vertexIndex) * 2], 2 * sizeof(f32));
		}

		// glTF texture coordinates have their origin at the top left (v grows downwards) while the normal map's green channel points
		// up. MikkTSpace takes the bitangent along growing v, so v is flipped here: the sign it returns is then the one glTF wants
		// (bitangent = cross(normal, tangent) * sign points to the top of the image, as the file's own tangents do).
		out[1] = 1.0f - out[1];
	}

	void SetTangent(
		const SMikkTSpaceContext* context,
		const float tangent[],
		const float sign,
		const int face,
		const int corner
	)
	{
		TangentJob& job = *static_cast<TangentJob*>(context->m_pUserData);
		f32* out =
			&job.m_CornerTangents[(static_cast<size_t>(face) * 3 + static_cast<size_t>(corner)) * render::TANGENT_COMPONENTS];
		out[0] = tangent[0];
		out[1] = tangent[1];
		out[2] = tangent[2];
		out[3] = sign;
	}

	// One vertex (and second UV pair, when `hasSecondUv`) per index slot of `primitive`.
	void UnindexCorners(
		const render::ModelPrimitive& primitive,
		bool hasSecondUv,
		std::vector<render::Vertex>& cornerVertices,
		std::vector<f32>& cornerSecondUv
	)
	{
		const render::MeshGeometry& mesh = primitive.m_Mesh;
		const size_t cornerCount = mesh.m_Indices.size();

		if (hasSecondUv)
		{
			cornerSecondUv.resize(cornerCount * 2);
		}

		for (size_t corner = 0; corner < cornerCount; ++corner)
		{
			const u32 vertexIndex = mesh.m_Indices[corner];
			cornerVertices[corner] = mesh.m_Vertices[vertexIndex];

			if (hasSecondUv)
			{
				std::memcpy
				(
					&cornerSecondUv[corner * 2],
					&primitive.m_SecondUv[static_cast<size_t>(vertexIndex) * 2],
					2 * sizeof(f32)
				);
			}
		}
	}

	// Widens the box to hold `position`; false for a position that is not finite.
	bool IncludePosition(const f32 (&position)[3], f32 (&minimum)[3], f32 (&maximum)[3])
	{
		bool isFinite = true;

		for (int axis = 0; axis < 3; ++axis)
		{
			isFinite = std::isfinite(position[axis]) ? isFinite : false;
			minimum[axis] = std::min(minimum[axis], position[axis]);
			maximum[axis] = std::max(maximum[axis], position[axis]);
		}

		return isFinite;
	}

	// MikkTSpace sorts positions into grid cells by (value - minimum) / extent and casts the result to an integer, which is
	// undefined for a NaN: a position that is not finite, or an extent that is zero or overflows, must not reach it.
	bool HasFiniteExtent(const render::MeshGeometry& mesh)
	{
		f32 minimum[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
		f32 maximum[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };

		for (const u32 index : mesh.m_Indices)
		{
			if (!IncludePosition(mesh.m_Vertices[index].m_Position, minimum, maximum))
			{
				return false;
			}
		}

		const f32 width = maximum[0] - minimum[0];
		const f32 height = maximum[1] - minimum[1];
		const f32 depth = maximum[2] - minimum[2];
		const f32 extent = std::max(width, std::max(height, depth));
		const bool isExtentFinite = std::isfinite(extent);

		return extent > 0.0f && isExtentFinite;
	}

	// Merge the corners of `primitive` that are identical in every stream (see below) and replace its vertices, indices,
	// tangents and second UV set by the welded ones. `cornerTangents` holds four floats per index slot.
	void WeldCorners(render::ModelPrimitive& primitive, const std::vector<f32>& cornerTangents)
	{
		render::MeshGeometry& mesh = primitive.m_Mesh;
		const size_t cornerCount = mesh.m_Indices.size();

		// Unindex: one entry per corner for every stream, then let meshoptimizer merge the corners that are identical in all of
		// them (same vertex, same tangent frame). Corners of one vertex with different frames stay apart: that is the seam split.
		std::vector<render::Vertex> cornerVertices(cornerCount);
		std::vector<f32> cornerSecondUv;
		const bool hasSecondUv = primitive.m_SecondUv.size() == mesh.m_Vertices.size() * 2;
		UnindexCorners(primitive, hasSecondUv, cornerVertices, cornerSecondUv);

		meshopt_Stream streams[3] =
		{
			{
				.data = cornerVertices.data(),
				.size = sizeof(render::Vertex),
				.stride = sizeof(render::Vertex),
			},
			{
				.data = cornerTangents.data(),
				.size = render::TANGENT_COMPONENTS * sizeof(f32),
				.stride = render::TANGENT_COMPONENTS * sizeof(f32),
			},
			{
				.data = cornerSecondUv.data(),
				.size = 2 * sizeof(f32),
				.stride = 2 * sizeof(f32),
			},
		};

		std::vector<u32> remap(cornerCount);
		const size_t uniqueCount =
			meshopt_generateVertexRemapMulti(remap.data(), nullptr, cornerCount, cornerCount, streams, hasSecondUv ? 3 : 2);

		std::vector<u32> newIndices(cornerCount);
		meshopt_remapIndexBuffer(newIndices.data(), nullptr, cornerCount, remap.data());
		std::vector<render::Vertex> newVertices(uniqueCount);
		meshopt_remapVertexBuffer(newVertices.data(), cornerVertices.data(), cornerCount, sizeof(render::Vertex), remap.data());

		std::vector<f32> newTangents(uniqueCount * render::TANGENT_COMPONENTS);
		meshopt_remapVertexBuffer
		(
			newTangents.data(),
			cornerTangents.data(),
			cornerCount,
			render::TANGENT_COMPONENTS * sizeof(f32),
			remap.data()
		);

		std::vector<f32> newSecondUv;

		if (hasSecondUv)
		{
			newSecondUv.resize(uniqueCount * 2);
			meshopt_remapVertexBuffer(newSecondUv.data(), cornerSecondUv.data(), cornerCount, 2 * sizeof(f32), remap.data());
		}

		mesh.m_Vertices.swap(newVertices);
		mesh.m_Indices.swap(newIndices);
		primitive.m_Tangents.swap(newTangents);
		primitive.m_SecondUv.swap(newSecondUv);
		// Levels of detail (if any) index the old vertices: they are rebuilt by the optimisation step that follows an import.
		primitive.m_Lods.clear();
		primitive.m_LodIndices.clear();
	}
} // namespace

namespace render
{
	bool GenerateTangents(render::ModelPrimitive& primitive, u32 uvSet)
	{
		MeshGeometry& mesh = primitive.m_Mesh;
		const size_t cornerCount = mesh.m_Indices.size();

		const size_t vertexCount = mesh.m_Vertices.size();
		const size_t secondUvCount = primitive.m_SecondUv.size();
		const bool isSecondUvMismatched = uvSet == 1 && secondUvCount != vertexCount * 2;

		if (cornerCount < 3 || vertexCount == 0 || uvSet > 1 || isSecondUvMismatched)
		{
			return false;
		}

		if (!HasFiniteExtent(mesh))
		{
			return false;
		}

		TangentJob job;
		job.m_Primitive = &primitive;
		job.m_UvSet = uvSet;
		job.m_CornerTangents.assign(cornerCount * render::TANGENT_COMPONENTS, 0.0f);
		SMikkTSpaceInterface callbacks = {};
		callbacks.m_getNumFaces = GetFaceCount;
		callbacks.m_getNumVerticesOfFace = GetVerticesOfFace;
		callbacks.m_getPosition = GetPosition;
		callbacks.m_getNormal = GetNormal;
		callbacks.m_getTexCoord = GetTexCoord;
		callbacks.m_setTSpaceBasic = SetTangent;
		SMikkTSpaceContext context = {};
		context.m_pInterface = &callbacks;
		context.m_pUserData = &job;

		if (genTangSpaceDefault(&context) == 0)
		{
			return false;
		}

		WeldCorners(primitive, job.m_CornerTangents);

		return true;
	}

	TangentReport GenerateModelTangents(ModelAsset& model, jobs::JobSystem* jobSystem, const std::atomic<bool>* cancel)
	{
		const u32 count = static_cast<u32>(model.m_Primitives.size());
		std::vector<u8> wasGenerated(count, 0);
		std::vector<u32> verticesBefore(count, 0);
		std::vector<u32> verticesAfter(count, 0);
		// Which primitives need tangents: a normal map on the material and none in the file. Only those become tasks.
		std::vector<u32> candidates;

		for (u32 i = 0; i < count; ++i)
		{
			const render::ModelPrimitive& primitive = model.m_Primitives[i];
			verticesBefore[i] = static_cast<u32>(primitive.m_Mesh.m_Vertices.size());
			verticesAfter[i] = verticesBefore[i];

			const bool isTangentsEmpty = primitive.m_Tangents.empty();
			const size_t materialCount = model.m_Materials.size();
			const bool isMaterialValid = primitive.m_Material != NO_MODEL_INDEX && primitive.m_Material < materialCount;

			if (!isTangentsEmpty || !isMaterialValid)
			{
				continue;
			}

			const ModelTextureSlot& normalTexture = model.m_Materials[primitive.m_Material].m_NormalTexture;

			if (normalTexture.m_Image != NO_MODEL_INDEX)
			{
				candidates.push_back(i);
			}
		}

		const auto generateRange = [&](u32 begin, u32 end, u32)
		{
			for (u32 k = begin; k < end && !IsImportCancelRequested(cancel); ++k)
			{
				const u32 i = candidates[k];
				// each task touches only its own primitive and report slots
				render::ModelPrimitive& primitive = model.m_Primitives[i];
				const ModelTextureSlot& normalMap = model.m_Materials[primitive.m_Material].m_NormalTexture;
				wasGenerated[i] = GenerateTangents(primitive, normalMap.m_TexCoord) ? 1 : 0;
				const std::vector<Vertex>& vertices = primitive.m_Mesh.m_Vertices;
				verticesAfter[i] = static_cast<u32>(vertices.size());
			}
		};

		const u32 candidateCount = static_cast<u32>(candidates.size());
		jobs::ParallelFor(jobSystem, "generate tangents", candidateCount, 1, generateRange);
		TangentReport report;
		report.m_PrimitiveCount = count;

		for (u32 i = 0; i < count; ++i)
		{
			report.m_GeneratedCount += wasGenerated[i];
			report.m_ImportedCount += (!wasGenerated[i] && !model.m_Primitives[i].m_Tangents.empty()) ? 1u : 0u;
			report.m_VertexCountBefore += verticesBefore[i];
			report.m_VertexCountAfter += verticesAfter[i];
		}

		return report;
	}
} // namespace render
