// Source/Render/Mesh.h
// Procedural meshes (cube, sphere, torus, cylinder, plane): vertex/index data on the CPU, with a bounding sphere.

#pragma once

#include <cstddef>
#include <vector>

#include "Core/BasicTypes.h"
#include "Core/Math.h"

namespace render
{
	// 36 bytes; the GPU vertex layout of the forward shaders (position, normal, uv, tangent).
	struct Vertex
	{
		f32 m_Position[3] = {};
		f32 m_Normal[3] = {};
		f32 m_Uv[2] = {};
		// glTF TANGENT: xyz the direction of growing u, w the bitangent sign (+1 or -1). All zero = the mesh has none, and the
		// bindless forward shaders derive the frame from the screen-space derivatives of the UVs instead.
		i8 m_Tangent[4] = {};
	};

	static_assert(sizeof(Vertex) == 36, "the forward pipelines (Renderer.cpp) and compiled materials read this stride");

	static_assert(offsetof(Vertex, m_Tangent) == 32);

	// Clamp and round glTF tangent components to signed normalized bytes.
	void PackTangent(const f32* tangent, i8 (&packed)[4]);

	struct MeshGeometry
	{
		std::vector<Vertex> m_Vertices;
		std::vector<u32> m_Indices;
		core::Sphere m_BoundingSphere;
	};

	enum class MeshShape : u8
	{
		CUBE,
		SPHERE,
		TORUS,
		CYLINDER,
		PLANE,
	};

	inline constexpr u32 MESH_SHAPE_COUNT = 5;

	// The count follows the last enumerator.
	static_assert(MESH_SHAPE_COUNT == static_cast<u32>(MeshShape::PLANE) + 1);

	// Unit-sized shapes centred on the origin: cube edge 1, sphere / cylinder diameter 1, torus outer diameter 1,
	// plane 1 x 1 in XZ facing +Y. `detail` multiplies the tessellation (1 = default).
	MeshGeometry MakeMesh(MeshShape shape, u32 detail = 1);

	// Returns a static string, or "?" for an unknown shape.
	const char* MeshShapeName(MeshShape shape);

	// Sets m_BoundingSphere to the bounding box centre and the farthest vertex distance from it.
	void ComputeBoundingSphere(MeshGeometry& mesh);
} // namespace render
