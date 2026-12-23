// Source/Render/Tests/TangentTests.cpp
// Host-free tests of the MikkTSpace wrapper: the frame follows the UVs (including a mirrored island), unit tangents orthogonal to
// the normals, vertices split at frame changes, the second UV set, which primitives are processed, serial equals parallel,
// and the importer (generated or file tangents).

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Jobs/JobSystem.h"
#include "Render/GLTFImport.h"
#include "Render/Tangents.h"

namespace
{
	bool Near(f32 a, f32 b, f32 tolerance = 1e-4f)
	{
		return std::fabs(a - b) <= tolerance;
	}

	// A quad in the XY plane facing +Z, two triangles, UV = (u * x, 1 - y) like a glTF texture whose top edge is at y = 1.
	render::ModelPrimitive MakeQuad(f32 uScale)
	{
		render::ModelPrimitive primitive;
		const f32 corners[4][2] =
		{
			{ 0, 0 },
			{ 1, 0 },
			{ 1, 1 },
			{ 0, 1 },
		};

		for (const auto& corner : corners)
		{
			render::Vertex vertex;
			vertex.m_Position[0] = corner[0];
			vertex.m_Position[1] = corner[1];
			vertex.m_Normal[2] = 1.0f;
			vertex.m_Uv[0] = uScale * corner[0];
			vertex.m_Uv[1] = 1.0f - corner[1];
			primitive.m_Mesh.m_Vertices.push_back(vertex);
		}

		primitive.m_Mesh.m_Indices = { 0, 1, 2, 0, 2, 3 };

		return primitive;
	}

	// bitangent = cross(normal, tangent) * sign, the glTF definition.
	void Bitangent(const f32 (&normal)[3], const f32* tangent, f32 (&out)[3])
	{
		out[0] = (normal[1] * tangent[2] - normal[2] * tangent[1]) * tangent[3];
		out[1] = (normal[2] * tangent[0] - normal[0] * tangent[2]) * tangent[3];
		out[2] = (normal[0] * tangent[1] - normal[1] * tangent[0]) * tangent[3];
	}
} // namespace

TEST_CASE("VertexTangentSnorm8RoundTrip")
{
	constexpr f32 MAX_ANGLE_ERROR_DEGREES = 0.5f;
	constexpr f32 RAD_TO_DEGREES = 57.2957795f;
	const f32 tangents[][4] =
	{
		{ 1.0f, 0.0f, 0.0f, 1.0f },
		{ 0.0f, -1.0f, 0.0f, -1.0f },
		{ 0.0f, 0.0f, 1.0f, 1.0f },
		{ 0.6f, 0.8f, 0.0f, -1.0f },
	};

	for (const auto& tangent : tangents)
	{
		i8 packed[4] = {};
		render::PackTangent(tangent, packed);
		const f32 x = packed[0] / 127.0f;
		const f32 y = packed[1] / 127.0f;
		const f32 z = packed[2] / 127.0f;
		const f32 dot = (x * tangent[0] + y * tangent[1] + z * tangent[2]) / std::sqrt(x * x + y * y + z * z);
		CHECK(std::acos(std::fmin(1.0f, std::fmax(-1.0f, dot))) * RAD_TO_DEGREES < MAX_ANGLE_ERROR_DEGREES);
		CHECK(packed[3] == (tangent[3] < 0.0f ? -127 : 127));
	}

	const f32 clamped[4] = { 2.0f, -2.0f, 0.0f, -1.0f };
	i8 packed[4] = {};
	render::PackTangent(clamped, packed);
	CHECK((packed[0] == 127 && packed[1] == -127 && packed[2] == 0 && packed[3] == -127));
	const f32 zero[4] = {};
	render::PackTangent(zero, packed);
	CHECK((packed[0] == 0 && packed[1] == 0 && packed[2] == 0 && packed[3] == 0));
}

TEST_CASE("TangentFollowsTheUvDirectionAndTheBitangentPointsUpTheImage")
{
	render::ModelPrimitive primitive = MakeQuad(1.0f);
	REQUIRE(render::GenerateTangents(primitive, 0));
	REQUIRE(primitive.m_Tangents.size() == primitive.m_Mesh.m_Vertices.size() * 4);

	for (size_t i = 0; i < primitive.m_Mesh.m_Vertices.size(); ++i)
	{
		const f32* tangent = &primitive.m_Tangents[i * 4];
		// u grows with x
		CHECK((Near(tangent[0], 1.0f) && Near(tangent[1], 0.0f) && Near(tangent[2], 0.0f)));

		f32 bitangent[3];
		Bitangent(primitive.m_Mesh.m_Vertices[i].m_Normal, tangent, bitangent);
		// the image's up (v decreasing) is +Y
		CHECK((Near(bitangent[1], 1.0f) && Near(bitangent[0], 0.0f)));
	}
}

TEST_CASE("MirroredUvsFlipTheSignNotTheBitangent")
{
	render::ModelPrimitive primitive = MakeQuad(-1.0f); // u decreases with x: a mirrored island
	REQUIRE(render::GenerateTangents(primitive, 0));

	for (size_t i = 0; i < primitive.m_Mesh.m_Vertices.size(); ++i)
	{
		const f32* tangent = &primitive.m_Tangents[i * 4];
		CHECK(Near(tangent[0], -1.0f)); // the tangent follows u, which now runs along -X
		CHECK(Near(tangent[3], -1.0f)); // and the handedness flag is negative
		f32 bitangent[3];
		Bitangent(primitive.m_Mesh.m_Vertices[i].m_Normal, tangent, bitangent);
		CHECK(Near(bitangent[1], 1.0f)); // the bitangent still points up the image
	}
}

TEST_CASE("TangentsAreUnitOrthogonalAndSeamsSplitVertices")
{
	render::ModelPrimitive primitive;
	primitive.m_Mesh = render::MakeMesh(render::MeshShape::SPHERE, 3);
	const size_t verticesBefore = primitive.m_Mesh.m_Vertices.size();
	const size_t trianglesBefore = primitive.m_Mesh.m_Indices.size() / 3;
	REQUIRE(render::GenerateTangents(primitive, 0));
	CHECK(primitive.m_Mesh.m_Indices.size() / 3 == trianglesBefore);
	CHECK(primitive.m_Mesh.m_Vertices.size() >= verticesBefore); // never fewer: seams add vertices
	bool isValid = primitive.m_Tangents.size() == primitive.m_Mesh.m_Vertices.size() * 4;

	for (size_t i = 0; isValid && i < primitive.m_Mesh.m_Vertices.size(); ++i)
	{
		const f32* tangent = &primitive.m_Tangents[i * 4];
		const f32* normal = primitive.m_Mesh.m_Vertices[i].m_Normal;
		const f32 length = std::sqrt(tangent[0] * tangent[0] + tangent[1] * tangent[1] + tangent[2] * tangent[2]);

		const f32 alignment = tangent[0] * normal[0] + tangent[1] * normal[1] + tangent[2] * normal[2];
		isValid = Near(length, 1.0f, 1e-3f) && std::fabs(alignment) < 0.2f && (tangent[3] == 1.0f || tangent[3] == -1.0f);
	}

	CHECK(isValid);
	std::printf("sphere tangents: %zu -> %zu vertices\n", verticesBefore, primitive.m_Mesh.m_Vertices.size());
}

TEST_CASE("SecondUvSetDrivesTheFrameWhenAsked")
{
	render::ModelPrimitive primitive = MakeQuad(1.0f);

	// UV set 1: the same quad with u and v swapped, so the tangent must run along +Y instead of +X.
	for (const render::Vertex& vertex : primitive.m_Mesh.m_Vertices)
	{
		primitive.m_SecondUv.push_back(1.0f - vertex.m_Position[1]);
		primitive.m_SecondUv.push_back(vertex.m_Position[0]);
	}

	render::ModelPrimitive other = primitive;
	REQUIRE(render::GenerateTangents(primitive, 1));
	CHECK((Near(primitive.m_Tangents[0], 0.0f) && Near(std::fabs(primitive.m_Tangents[1]), 1.0f)));
	REQUIRE(render::GenerateTangents(other, 0));
	CHECK(Near(other.m_Tangents[0], 1.0f));
	render::ModelPrimitive withoutSecondSet = MakeQuad(1.0f);
	CHECK(!render::GenerateTangents(withoutSecondSet, 1)); // no such UV set: unchanged
	CHECK((withoutSecondSet.m_Tangents.empty() && withoutSecondSet.m_Mesh.m_Vertices.size() == 4));
}

TEST_CASE("OnlyNormalMappedPrimitivesWithoutTangentsAreProcessed")
{
	const auto makeModel = []()
	{
		render::ModelAsset model;
		render::ModelMaterial normalMapped;
		normalMapped.m_NormalTexture.m_Image = 0;
		model.m_Materials.push_back(normalMapped);
		model.m_Materials.push_back(render::ModelMaterial{}); // no normal map
		model.m_Images.push_back(render::ModelImage{});

		for (u32 i = 0; i < 6; ++i)
		{
			render::ModelPrimitive primitive = MakeQuad(1.0f);
			primitive.m_Material = i % 3 == 2 ? 1u : 0u; // every third has no normal map

			if (i == 1)
			{
				primitive.m_Tangents.assign(16, 0.5f); // this one came with tangents from the file
			}

			model.m_Primitives.push_back(primitive);
		}

		return model;
	};

	render::ModelAsset serial = makeModel();
	render::ModelAsset parallel = makeModel();
	jobs::JobSystem jobSystem({ .m_WorkerThreadCount = 3 });
	const render::TangentReport serialReport = render::GenerateModelTangents(serial, nullptr);
	const render::TangentReport parallelReport = render::GenerateModelTangents(parallel, &jobSystem);
	// 0, 3 and 4 (1 has tangents, 2 and 5 no map)
	CHECK((serialReport.m_PrimitiveCount == 6 && serialReport.m_GeneratedCount == 3));
	CHECK(serialReport.m_ImportedCount == 1);
	CHECK(serialReport.m_GeneratedCount == parallelReport.m_GeneratedCount);

	for (size_t i = 0; i < serial.m_Primitives.size(); ++i)
	{
		CHECK(serial.m_Primitives[i].m_Tangents == parallel.m_Primitives[i].m_Tangents);
		CHECK(serial.m_Primitives[i].m_Mesh.m_Indices == parallel.m_Primitives[i].m_Mesh.m_Indices);
	}

	// untouched
	CHECK((serial.m_Primitives[1].m_Tangents.size() == 16 &&
		serial.m_Primitives[1].m_Tangents[0] == 0.5f));

	CHECK(serial.m_Primitives[2].m_Tangents.empty());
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

	// One triangle in the XY plane with UVs and a normal map (a 1 x 1 PNG); `withTangents` adds a TANGENT attribute pointing along -X.
	std::string TriangleWithNormalMap(bool withTangents)
	{
		const f32 positions[9] = { 0, 0, 0, 1, 0, 0, 0, 1, 0 };
		const f32 normals[9] = { 0, 0, 1, 0, 0, 1, 0, 0, 1 };
		const f32 uvs[6] = { 0, 1, 1, 1, 0, 0 };
		const f32 tangents[12] = { -1, 0, 0, 1, -1, 0, 0, 1, -1, 0, 0, 1 };
		const u16 indices[4] = { 0, 1, 2, 0 };
		std::vector<u8> bytes(36 + 36 + 24 + 48 + 8);
		std::memcpy(bytes.data(), positions, 36);
		std::memcpy(bytes.data() + 36, normals, 36);
		std::memcpy(bytes.data() + 72, uvs, 24);
		std::memcpy(bytes.data() + 96, tangents, 48);
		std::memcpy(bytes.data() + 144, indices, 8);
		std::string text =
			R"({ "asset": { "version": "2.0" }, "scene": 0, "scenes": [ { "nodes": [ 0 ] } ], "nodes": [ { "mesh": 0 } ],
      "meshes": [ { "primitives": [ { "attributes": { "POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2)";
		text += withTangents ? R"(, "TANGENT": 3)" : "";
		text += R"( }, "indices": 4, "material": 0 } ] } ],
      "materials": [ { "normalTexture": { "index": 0 } } ],
      "textures": [ { "source": 0 } ],
      "images": [ { "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAE0lEQVR4nGP4z8DwHwyBNAg0AABJSQl4KKDbdwAAAABJRU5ErkJggg==" } ],
      "buffers": [ { "byteLength": 152, "uri": "data:application/octet-stream;base64,)";
		text += Base64(bytes);
		text += R"(" } ],
      "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 36 }, { "buffer": 0, "byteOffset": 36, "byteLength": 36 },
        { "buffer": 0, "byteOffset": 72, "byteLength": 24 }, { "buffer": 0, "byteOffset": 96, "byteLength": 48 },
        { "buffer": 0, "byteOffset": 144, "byteLength": 6 } ],
      "accessors": [
        { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
        { "bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3" },
        { "bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC2" },
        { "bufferView": 3, "componentType": 5126, "count": 3, "type": "VEC4" },
        { "bufferView": 4, "componentType": 5123, "count": 3, "type": "SCALAR" } ] })";

		return text;
	}
} // namespace

TEST_CASE("ImporterGeneratesTangentsOrKeepsTheFilesOwn")
{
	render::ModelAsset generated;
	render::ModelAsset fromFile;
	render::ModelAsset disabled;
	render::GLTFReport generatedReport;
	render::GLTFReport fileReport;
	render::GLTFReport disabledReport;
	const std::string withoutTangents = TriangleWithNormalMap(false);
	const std::string withTangents = TriangleWithNormalMap(true);
	REQUIRE(render::ImportGLTFMemory
	(
		reinterpret_cast<const u8*>(withoutTangents.data()),
		withoutTangents.size(),
		"",
		generated,
		generatedReport
	));

	REQUIRE(render::ImportGLTFMemory
	(
		reinterpret_cast<const u8*>(withTangents.data()),
		withTangents.size(),
		"",
		fromFile,
		fileReport
	));

	REQUIRE(render::ImportGLTFMemory
	(
		reinterpret_cast<const u8*>(withoutTangents.data()),
		withoutTangents.size(),
		"",
		disabled,
		disabledReport,
		{ .m_AreTangentsGenerated = false }
	));

	CHECK((generatedReport.m_Tangents.m_GeneratedCount == 1 &&
		!generated.m_Primitives[0].m_Tangents.empty()));

	// u grows along +X in the file's UVs
	CHECK(Near(generated.m_Primitives[0].m_Tangents[0], 1.0f));

	CHECK((fileReport.m_Tangents.m_GeneratedCount == 0 && fileReport.m_Tangents.m_ImportedCount == 1));

	REQUIRE(fromFile.m_Primitives[0].m_Tangents.size() == fromFile.m_Primitives[0].m_Mesh.m_Vertices.size() * 4);

	// the file's tangent (-X) is kept, not replaced
	CHECK(Near(fromFile.m_Primitives[0].m_Tangents[0], -1.0f));

	CHECK(disabled.m_Primitives[0].m_Tangents.empty());
}

TEST_CASE("PositionsWithoutAFiniteExtentGetNoTangents")
{
	render::ModelPrimitive onePoint = MakeQuad(1.0f);
	onePoint.m_Mesh.m_Indices = { 0, 0, 0, 0, 0, 0 };
	CHECK_FALSE(render::GenerateTangents(onePoint, 0));
	CHECK(onePoint.m_Tangents.empty());

	render::ModelPrimitive notANumber = MakeQuad(1.0f);
	notANumber.m_Mesh.m_Vertices[2].m_Position[1] = std::numeric_limits<f32>::quiet_NaN();
	CHECK_FALSE(render::GenerateTangents(notANumber, 0));

	render::ModelPrimitive overflowing = MakeQuad(1.0f);
	overflowing.m_Mesh.m_Vertices[0].m_Position[0] = -std::numeric_limits<f32>::max();
	overflowing.m_Mesh.m_Vertices[1].m_Position[0] = std::numeric_limits<f32>::max();
	CHECK_FALSE(render::GenerateTangents(overflowing, 0));
}

TEST_CASE("ManyZeroAreaTrianglesDoNotHoldUpTheTangents")
{
	constexpr u32 QUAD_COUNT = 80000;
	constexpr u32 ZERO_AREA_COUNT = 40000;
	constexpr f64 MAXIMUM_SECONDS = 10.0; // well under a second when no triangle is searched for another
	render::ModelPrimitive primitive;
	render::MeshGeometry& mesh = primitive.m_Mesh;

	for (u32 quad = 0; quad < QUAD_COUNT; ++quad)
	{
		const render::ModelPrimitive part = MakeQuad(1.0f);

		for (render::Vertex vertex : part.m_Mesh.m_Vertices)
		{
			vertex.m_Position[0] += 2.0f * static_cast<f32>(quad % 200);
			vertex.m_Position[1] += 2.0f * static_cast<f32>(quad / 200);
			mesh.m_Vertices.push_back(vertex);
		}

		for (const u32 index : part.m_Mesh.m_Indices)
		{
			mesh.m_Indices.push_back(quad * 4 + index);
		}
	}

	// stitched strips end in triangles that name one vertex twice; these are of the quads listed last
	for (u32 i = 0; i < ZERO_AREA_COUNT; ++i)
	{
		const u32 vertex = static_cast<u32>(mesh.m_Vertices.size()) - 1 - i;
		mesh.m_Indices.insert(mesh.m_Indices.end(), { vertex, vertex, vertex - 1 });
	}

	const size_t vertexCount = mesh.m_Vertices.size();
	const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	REQUIRE(render::GenerateTangents(primitive, 0));
	const f64 seconds = std::chrono::duration<f64>(std::chrono::steady_clock::now() - start).count();
	MESSAGE("tangents after ", seconds, " s");
	CHECK(seconds < MAXIMUM_SECONDS);

	// The triangles without an area take the tangents of the others: they add no vertex.
	CHECK(mesh.m_Vertices.size() == vertexCount);
	CHECK(mesh.m_Indices.size() == (static_cast<size_t>(QUAD_COUNT) * 2 + ZERO_AREA_COUNT) * 3);
}
