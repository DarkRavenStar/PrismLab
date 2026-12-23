// Source/Render/Mesh.cpp
// Procedural mesh generators.

#include "Mesh.h"

#include <algorithm>
#include <cmath>

void render::PackTangent(const f32* tangent, i8 (&packed)[4])
{
	constexpr f32 SNORM8_MAX = 127.0f;

	for (u32 c = 0; c < 4; ++c)
	{
		packed[c] = static_cast<i8>(std::round(std::clamp(tangent[c], -1.0f, 1.0f) * SNORM8_MAX));
	}
}

namespace
{

	constexpr u32 SPHERE_SEGMENTS = 24;
	constexpr u32 SPHERE_RINGS = 16;
	constexpr u32 TORUS_MAJOR_SEGMENTS = 24;
	constexpr u32 TORUS_MINOR_SEGMENTS = 12;
	constexpr u32 CYLINDER_SEGMENTS = 24;
	constexpr f32 TORUS_MAJOR_RADIUS = 0.35f;
	constexpr f32 TORUS_MINOR_RADIUS = 0.15f;

	render::Vertex MakeVertex(core::Vec3 position, core::Vec3 normal, f32 u, f32 v)
	{
		return
		{
			.m_Position = { position.x, position.y, position.z },
			.m_Normal = { normal.x, normal.y, normal.z },
			.m_Uv = { u, v },
		};
	}

	// Appends the two triangles of the quad whose first corner is `a`; `stride` is the vertex count of one grid row.
	void AddGridQuad(render::MeshGeometry& mesh, u32 a, u32 stride, bool isWindingFlipped)
	{
		const u32 b = a + 1;
		const u32 c = a + stride;
		const u32 d = c + 1;

		if (isWindingFlipped)
		{
			mesh.m_Indices.insert(mesh.m_Indices.end(), { a, b, c, b, d, c });

			return;
		}

		mesh.m_Indices.insert(mesh.m_Indices.end(), { a, c, b, b, c, d });
	}

	// A grid of (columns x rows) quads over a surface; `at` maps (u, v) in 0..1 to a position and writes the normal.
	// `flip` swaps the winding so the front face (counter-clockwise) points outwards for the surface's parametrisation.
	template <typename SurfaceFunction>
	void AddGrid(render::MeshGeometry& mesh, u32 columns, u32 rows, SurfaceFunction surface, bool isWindingFlipped)
	{
		const u32 first = static_cast<u32>(mesh.m_Vertices.size());

		for (u32 row = 0; row <= rows; ++row)
		{
			for (u32 column = 0; column <= columns; ++column)
			{
				const f32 u = static_cast<f32>(column) / static_cast<f32>(columns);
				const f32 v = static_cast<f32>(row) / static_cast<f32>(rows);
				core::Vec3 normal;
				const core::Vec3 position = surface(u, v, normal);
				mesh.m_Vertices.push_back(MakeVertex(position, normal, u, v));
			}
		}

		const u32 stride = columns + 1;

		for (u32 row = 0; row < rows; ++row)
		{
			for (u32 column = 0; column < columns; ++column)
			{
				const u32 a = first + row * stride + column;
				AddGridQuad(mesh, a, stride, isWindingFlipped);
			}
		}
	}

	// Six faces: normal, then two tangent axes (u, v) with u x v = normal, so the quad is counter-clockwise from outside.
	constexpr core::Vec3 CUBE_FACES[6][3] =
	{
		{
			{
				.x = 1,
				.y = 0,
				.z = 0,
			},
			{
				.x = 0,
				.y = 0,
				.z = -1,
			},
			{
				.x = 0,
				.y = 1,
				.z = 0,
			},
		},
		{
			{
				.x = -1,
				.y = 0,
				.z = 0,
			},
			{
				.x = 0,
				.y = 0,
				.z = 1,
			},
			{
				.x = 0,
				.y = 1,
				.z = 0,
			},
		},
		{
			{
				.x = 0,
				.y = 1,
				.z = 0,
			},
			{
				.x = 1,
				.y = 0,
				.z = 0,
			},
			{
				.x = 0,
				.y = 0,
				.z = -1,
			},
		},
		{
			{
				.x = 0,
				.y = -1,
				.z = 0,
			},
			{
				.x = 1,
				.y = 0,
				.z = 0,
			},
			{
				.x = 0,
				.y = 0,
				.z = 1,
			},
		},
		{
			{
				.x = 0,
				.y = 0,
				.z = 1,
			},
			{
				.x = 1,
				.y = 0,
				.z = 0,
			},
			{
				.x = 0,
				.y = 1,
				.z = 0,
			},
		},
		{
			{
				.x = 0,
				.y = 0,
				.z = -1,
			},
			{
				.x = -1,
				.y = 0,
				.z = 0,
			},
			{
				.x = 0,
				.y = 1,
				.z = 0,
			},
		},
	};

	void MakeCube(render::MeshGeometry& mesh)
	{
		for (const auto& face : CUBE_FACES)
		{
			const u32 first = static_cast<u32>(mesh.m_Vertices.size());

			for (u32 corner = 0; corner < 4; ++corner)
			{
				const f32 u = (corner & 1) ? 0.5f : -0.5f;
				const f32 v = (corner & 2) ? 0.5f : -0.5f;
				const core::Vec3 p = face[0] * 0.5f + face[1] * u + face[2] * v;
				mesh.m_Vertices.push_back(MakeVertex(p, face[0], u + 0.5f, v + 0.5f));
			}

			mesh.m_Indices.insert(mesh.m_Indices.end(), { first, first + 1, first + 3, first, first + 3, first + 2 });
		}
	}

	void MakeSphere(render::MeshGeometry& mesh, u32 detail)
	{
		AddGrid
		(
			mesh,
			SPHERE_SEGMENTS * detail,
			SPHERE_RINGS * detail,
			[](f32 u, f32 v, core::Vec3& normal)
			{
				const f32 phi = v * core::PI;
				const f32 theta = u * 2.0f * core::PI;
				normal =
				{
					.x = std::sin(phi) * std::cos(theta),
					.y = std::cos(phi),
					.z = std::sin(phi) * std::sin(theta),
				};

				return normal * 0.5f;
			},
			true
		);
	}

	void MakeTorus(render::MeshGeometry& mesh, u32 detail)
	{
		AddGrid
		(
			mesh,
			TORUS_MAJOR_SEGMENTS * detail,
			TORUS_MINOR_SEGMENTS * detail,
			[](f32 u, f32 v, core::Vec3& normal)
			{
				const f32 theta = u * 2.0f * core::PI;
				const f32 phi = v * 2.0f * core::PI;
				const core::Vec3 ring =
				{
					.x = std::cos(theta),
					.y = 0.0f,
					.z = std::sin(theta),
				};

				normal = ring * std::cos(phi) +
					core::Vec3
					{
						.x = 0.0f,
						.y = std::sin(phi),
						.z = 0.0f,
					};

				return ring * TORUS_MAJOR_RADIUS + normal * TORUS_MINOR_RADIUS;
			},
			false
		);
	}

	void MakeCylinder(render::MeshGeometry& mesh, u32 detail)
	{
		const u32 segments = CYLINDER_SEGMENTS * detail;
		AddGrid
		(
			mesh,
			segments,
			1,
			[](f32 u, f32 v, core::Vec3& normal)
			{
				const f32 theta = u * 2.0f * core::PI;
				normal =
				{
					.x = std::cos(theta),
					.y = 0.0f,
					.z = std::sin(theta),
				};

				return core::Vec3
				{
					.x = normal.x * 0.5f,
					.y = v - 0.5f,
					.z = normal.z * 0.5f,
				};
			},
			false
		);

		for (u32 cap = 0; cap < 2; ++cap)
		{
			const f32 y = cap == 0 ? 0.5f : -0.5f;
			const core::Vec3 normal =
			{
				.x = 0.0f,
				.y = cap == 0 ? 1.0f : -1.0f,
				.z = 0.0f,
			};

			const u32 center = static_cast<u32>(mesh.m_Vertices.size());
			mesh.m_Vertices.push_back(MakeVertex
			(
				{
					.x = 0.0f,
					.y = y,
					.z = 0.0f,
				},
				normal,
				0.5f,
				0.5f
			));

			for (u32 i = 0; i <= segments; ++i)
			{
				const f32 theta = static_cast<f32>(i) / static_cast<f32>(segments) * 2.0f * core::PI;
				const f32 c = std::cos(theta);
				const f32 s = std::sin(theta);
				mesh.m_Vertices.push_back(MakeVertex
				(
					{
						.x = c * 0.5f,
						.y = y,
						.z = s * 0.5f,
					},
					normal,
					c * 0.5f + 0.5f,
					s * 0.5f + 0.5f
				));
			}

			for (u32 i = 0; i < segments; ++i)
			{
				const u32 a = center + 1 + i;
				const bool isTopCap = cap == 0;
				const u32 secondCorner = isTopCap ? a + 1 : a;
				const u32 thirdCorner = isTopCap ? a : a + 1;
				mesh.m_Indices.insert(mesh.m_Indices.end(), { center, secondCorner, thirdCorner });
			}
		}
	}

	void MakePlane(render::MeshGeometry& mesh)
	{
		const core::Vec3 normal =
		{
			.x = 0.0f,
			.y = 1.0f,
			.z = 0.0f,
		};

		mesh.m_Vertices.push_back(MakeVertex
		(
			{
				.x = -0.5f,
				.y = 0.0f,
				.z = -0.5f,
			},
			normal,
			0.0f,
			0.0f
		));

		mesh.m_Vertices.push_back(MakeVertex
		(
			{
				.x = 0.5f,
				.y = 0.0f,
				.z = -0.5f,
			},
			normal,
			1.0f,
			0.0f
		));

		mesh.m_Vertices.push_back(MakeVertex
		(
			{
				.x = -0.5f,
				.y = 0.0f,
				.z = 0.5f,
			},
			normal,
			0.0f,
			1.0f
		));

		mesh.m_Vertices.push_back(MakeVertex
		(
			{
				.x = 0.5f,
				.y = 0.0f,
				.z = 0.5f,
			},
			normal,
			1.0f,
			1.0f
		));

		mesh.m_Indices = { 0, 2, 1, 1, 2, 3 };
	}

	bool IsPositionFinite(const render::Vertex& vertex)
	{
		const bool isXFinite = std::isfinite(vertex.m_Position[0]);
		const bool isYFinite = std::isfinite(vertex.m_Position[1]);
		const bool isZFinite = std::isfinite(vertex.m_Position[2]);

		return isXFinite && isYFinite && isZFinite;
	}
} // namespace

namespace render
{
	void ComputeBoundingSphere(render::MeshGeometry& mesh)
	{
		if (mesh.m_Vertices.empty())
		{
			mesh.m_BoundingSphere = {};

			return;
		}

		core::Vec3 low =
		{
			.x = 1e30f,
			.y = 1e30f,
			.z = 1e30f,
		};

		core::Vec3 high =
		{
			.x = -1e30f,
			.y = -1e30f,
			.z = -1e30f,
		};

		for (const render::Vertex& v : mesh.m_Vertices)
		{
			const bool isFinite = IsPositionFinite(v);

			if (!isFinite)
			{
				continue; // an infinite corner would move the sphere, and the camera that frames it, out of the world
			}

			low =
			{
				.x = std::fmin(low.x, v.m_Position[0]),
				.y = std::fmin(low.y, v.m_Position[1]),
				.z = std::fmin(low.z, v.m_Position[2]),
			};

			high =
			{
				.x = std::fmax(high.x, v.m_Position[0]),
				.y = std::fmax(high.y, v.m_Position[1]),
				.z = std::fmax(high.z, v.m_Position[2]),
			};
		}

		const core::Vec3 center = (low + high) * 0.5f;
		f32 radius = 0.0f;

		for (const render::Vertex& v : mesh.m_Vertices)
		{
			const bool isFinite = IsPositionFinite(v);

			if (!isFinite)
			{
				continue;
			}

			radius = std::fmax
			(
				radius,
				Length
				(
					core::Vec3
					{
						.x = v.m_Position[0],
						.y = v.m_Position[1],
						.z = v.m_Position[2],
					} -
					center
				)
			);
		}

		mesh.m_BoundingSphere = { .m_Center = center, .m_Radius = radius };
	}

	render::MeshGeometry MakeMesh(render::MeshShape shape, u32 detail)
	{
		const u32 d = std::max(detail, 1u);
		render::MeshGeometry mesh;

		switch (shape)
		{
			case render::MeshShape::CUBE: MakeCube(mesh); break;
			case render::MeshShape::SPHERE: MakeSphere(mesh, d); break;
			case render::MeshShape::TORUS: MakeTorus(mesh, d); break;
			case render::MeshShape::CYLINDER: MakeCylinder(mesh, d); break;
			case render::MeshShape::PLANE: MakePlane(mesh); break;
		}

		render::ComputeBoundingSphere(mesh);

		return mesh;
	}

	const char* MeshShapeName(render::MeshShape shape)
	{
		switch (shape)
		{
			case render::MeshShape::CUBE: return "cube";
			case render::MeshShape::SPHERE: return "sphere";
			case render::MeshShape::TORUS: return "torus";
			case render::MeshShape::CYLINDER: return "cylinder";
			case render::MeshShape::PLANE: return "plane";
		}

		return "?";
	}
} // namespace render
