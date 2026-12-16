// Source/Render/Mesh.h
// Procedural meshes (cube, sphere, torus, cylinder, plane): vertex/index data on the CPU, with a bounding sphere.

#pragma once

#include <vector>

#include "Core/BasicTypes.h"
#include "Core/Math.h"

namespace render
{
	// 32 bytes; the GPU vertex layout of the forward shader (position, normal, uv).
	struct Vertex
	{
		f32 m_Position[3] = {};
		f32 m_Normal[3] = {};
		f32 m_Uv[2] = {};
	};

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

	inline constexpr u32 COUNT = 5;

	// Unit-sized shapes centred on the origin: cube edge 1, sphere / cylinder diameter 1, torus outer diameter 1,
	// plane 1 x 1 in XZ facing +Y. `detail` multiplies the tessellation (1 = default).
	MeshGeometry MakeMesh(MeshShape shape, u32 detail = 1);

	// Returns a static string, or "?" for an unknown shape.
	const char* MeshShapeName(MeshShape shape);

	// Sets m_BoundingSphere to the bounding box centre and the farthest vertex distance from it.
	void ComputeBoundingSphere(MeshGeometry& mesh);
} // namespace render
