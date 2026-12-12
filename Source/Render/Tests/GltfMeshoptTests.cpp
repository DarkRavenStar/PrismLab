// Source/Render/Tests/GltfMeshoptTests.cpp
// Host-free tests of EXT_meshopt_compression in the glTF importer. Each file is generated here: one triangle, compressed with
// the meshoptimizer encoders, with the compressed streams in a base64 buffer and a fallback buffer without bytes.
#include <string>
#include <vector>

#include "doctest/doctest.h"
#include "meshoptimizer.h"

#include "Core/Study/TrackingAllocator.h"
#include "Render/GltfImport.h"
#include "Render/GltfMeshopt.h"

using namespace render;

namespace
{
	// One compressed buffer view of a generated file.
	struct CompressedView
	{
		std::vector<u8> m_Stream = {};
		u64 m_Stride = 0;
		u64 m_Count = 0;
		const char* m_Mode = "ATTRIBUTES";
		const char* m_Filter = "NONE";
	};

	// The triangle (0,0,0) (1,0,0) (0,1,0).
	const f32 TRIANGLE_POSITIONS[9] =
	{
		0.0f, 0.0f, 0.0f,
		1.0f, 0.0f, 0.0f,
		0.0f, 1.0f, 0.0f,
	};
	constexpr u32 TRIANGLE_VERTEX_COUNT = 3;
	constexpr u32 POSITION_BYTES = 3 * sizeof(f32);

	// The extension allows version 0 of the vertex stream.
	CompressedView AttributeView(
		const void* elements,
		u32 count,
		u32 stride,
		const char* filter = "NONE"
	)
	{
		CompressedView view{
			.m_Stride = stride,
			.m_Count = count,
			.m_Filter = filter,
		};

		view.m_Stream.resize(meshopt_encodeVertexBufferBound(count, stride));
		view.m_Stream.resize(meshopt_encodeVertexBufferLevel
		(
			view.m_Stream.data(),
			view.m_Stream.size(),
			elements,
			count,
			stride,
			2,
			0
		));

		return view;
	}

	CompressedView TriangleListView(const std::vector<u32>& indices, u32 stride)
	{
		CompressedView view{
			.m_Stride = stride,
			.m_Count = indices.size(),
			.m_Mode = "TRIANGLES",
		};

		view.m_Stream.resize(meshopt_encodeIndexBufferBound(indices.size(), TRIANGLE_VERTEX_COUNT));
		view.m_Stream.resize(meshopt_encodeIndexBuffer
		(
			view.m_Stream.data(),
			view.m_Stream.size(),
			indices.data(),
			indices.size()
		));

		return view;
	}

	// `indexBound` is one more than the largest index.
	CompressedView IndexSequenceView(const std::vector<u32>& indices, u32 stride, u32 indexBound)
	{
		CompressedView view{
			.m_Stride = stride,
			.m_Count = indices.size(),
			.m_Mode = "INDICES",
		};

		view.m_Stream.resize(meshopt_encodeIndexSequenceBound(indices.size(), indexBound));
		view.m_Stream.resize(meshopt_encodeIndexSequence
		(
			view.m_Stream.data(),
			view.m_Stream.size(),
			indices.data(),
			indices.size()
		));

		return view;
	}

	std::string Base64(const std::vector<u8>& bytes)
	{
		const char* const digits =
			"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		std::string text;

		for (size_t i = 0; i < bytes.size(); i += 3)
		{
			const size_t left = bytes.size() - i;
			const u32 group = (u32{ bytes[i] } << 16) | (left > 1 ? u32{ bytes[i + 1] } << 8 : 0u) |
				(left > 2 ? u32{ bytes[i + 2] } : 0u);
			text += digits[(group >> 18) & 63];
			text += digits[(group >> 12) & 63];
			text += left > 1 ? digits[(group >> 6) & 63] : '=';
			text += left > 2 ? digits[group & 63] : '=';
		}

		return text;
	}

	// A .gltf that requires the extension: buffer 0 holds the streams, buffer 1 is the fallback without bytes, and buffer view
	// i is views[i]. `accessors` is the JSON list; accessor 0 is the positions, accessor 1 the indices.
	std::string MeshoptGltf(const std::vector<CompressedView>& views, const std::string& accessors)
	{
		std::vector<u8> streams;
		u64 fallbackBytes = 0;
		std::string viewList;

		for (const CompressedView& view : views)
		{
			const u64 bytes = view.m_Stride * view.m_Count;
			viewList += std::string(viewList.empty() ? "" : ",") +
				"{ \"buffer\": 1, \"byteOffset\": " + std::to_string(fallbackBytes) +
				", \"byteLength\": " + std::to_string(bytes) +
				", \"extensions\": { \"EXT_meshopt_compression\": { \"buffer\": 0, \"byteOffset\": " +
				std::to_string(streams.size()) +
				", \"byteLength\": " + std::to_string(view.m_Stream.size()) +
				", \"byteStride\": " + std::to_string(view.m_Stride) +
				", \"count\": " + std::to_string(view.m_Count) + ", \"mode\": \"" + view.m_Mode +
				"\", \"filter\": \"" + view.m_Filter + "\" } } }";
			fallbackBytes += (bytes + 3) / 4 * 4;
			streams.insert(streams.end(), view.m_Stream.begin(), view.m_Stream.end());
		}

		return std::string
			   (
				   "{ \"asset\": { \"version\": \"2.0\" },"
				   " \"extensionsUsed\": [ \"EXT_meshopt_compression\" ],"
				   " \"extensionsRequired\": [ \"EXT_meshopt_compression\" ],"
				   " \"scene\": 0, \"scenes\": [ { \"nodes\": [ 0 ] } ], \"nodes\": [ { \"mesh\": 0 } ],"
				   " \"meshes\": [ { \"primitives\": [ { \"attributes\": { \"POSITION\": 0 }, \"indices\": 1 } ] } ],"
				   " \"buffers\": [ { \"byteLength\": "
			   ) +
			std::to_string(streams.size()) + ", \"uri\": \"data:application/octet-stream;base64," +
			Base64(streams) + "\" }, { \"byteLength\": " + std::to_string(fallbackBytes) +
			", \"extensions\": { \"EXT_meshopt_compression\": { \"fallback\": true } } } ],"
			" \"bufferViews\": [ " +
			viewList + " ], \"accessors\": [ " + accessors + " ] }";
	}

	// `positionExtra` adds members to the position accessor (a "sparse" object).
	std::string TriangleAccessors(u32 indexComponentType, const char* positionExtra = "")
	{
		return std::string
			   (
				   "{ \"bufferView\": 0, \"componentType\": 5126, \"count\": 3, \"type\": \"VEC3\""
			   ) +
			positionExtra +
			" }, { \"bufferView\": 1, \"componentType\": " + std::to_string(indexComponentType) +
			", \"count\": 3, \"type\": \"SCALAR\" }";
	}

	bool Import(
		const std::string& text,
		ModelAsset& model,
		GltfReport& report,
		const GltfImportOptions& options
	)
	{
		return ImportGltfMemory
		(
			reinterpret_cast<const u8*>(text.data()),
			text.size(),
			"",
			model,
			report,
			options
		);
	}

	// Without the mesh optimisation, which reorders vertices.
	GltfImportOptions PlainOptions()
	{
		GltfImportOptions options;
		options.m_IsMeshOptimized = false;

		return options;
	}

	void CheckTriangle(const ModelAsset& model)
	{
		REQUIRE(model.m_Primitives.size() == 1);
		const MeshGeometry& mesh = model.m_Primitives[0].m_Mesh;
		REQUIRE((mesh.m_Vertices.size() == 3 && mesh.m_Indices.size() == 3));
		CHECK((mesh.m_Indices[0] == 0 && mesh.m_Indices[1] == 1 && mesh.m_Indices[2] == 2));

		for (u32 vertex = 0; vertex < TRIANGLE_VERTEX_COUNT; ++vertex)
		{
			for (u32 axis = 0; axis < 3; ++axis)
			{
				CHECK
				(
					mesh.m_Vertices[vertex].m_Position[axis] ==
					TRIANGLE_POSITIONS[vertex * 3 + axis]
				);
			}
		}
	}
} // namespace

TEST_CASE("MeshoptCompressedGeometryImports")
{
	const std::vector<u32> indices = { 0, 1, 2 };
	const CompressedView positions =
		AttributeView(TRIANGLE_POSITIONS, TRIANGLE_VERTEX_COUNT, POSITION_BYTES);

	// The exponential filter stores each float as exponent and mantissa; 0 and 1 survive it exactly.
	constexpr int EXPONENTIAL_MANTISSA_BITS = 15;
	u32 filtered[9] = {};
	meshopt_encodeFilterExp
	(
		filtered,
		TRIANGLE_VERTEX_COUNT,
		POSITION_BYTES,
		EXPONENTIAL_MANTISSA_BITS,
		TRIANGLE_POSITIONS,
		meshopt_EncodeExpSeparate
	);

	const CompressedView filteredPositions =
		AttributeView(filtered, TRIANGLE_VERTEX_COUNT, POSITION_BYTES, "EXPONENTIAL");

	const std::string files[] =
	{
		MeshoptGltf({ positions, TriangleListView(indices, 2) }, TriangleAccessors(5123)),
		MeshoptGltf
		(
			{ positions, IndexSequenceView(indices, 4, TRIANGLE_VERTEX_COUNT) },
			TriangleAccessors(5125)
		),
		MeshoptGltf({ filteredPositions, TriangleListView(indices, 4) }, TriangleAccessors(5125)),
	};

	jobs::JobSystem jobSystem({ .m_WorkerThreadCount = 2 });

	for (const std::string& file : files)
	{
		for (jobs::JobSystem* const jobsToUse :
			 { static_cast<jobs::JobSystem*>(nullptr), &jobSystem })
		{
			core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(),
											 .m_Name = "meshopt" };

			GltfImportOptions options = PlainOptions();
			options.m_Allocator = core::TrackingAllocator(tracker);
			options.m_Jobs = jobsToUse;
			ModelAsset model;
			GltfReport report;
			const bool isImported = Import(file, model, report, options);
			REQUIRE_MESSAGE(isImported, report.m_Error.c_str());
			CheckTriangle(model);
			// the decoded views went back with the rest
			CHECK(core::ReportLeaks(tracker, false) == 0);
		}
	}
}

TEST_CASE("MeshoptDecodingSwitchedOffRefusesTheFileThatRequiresIt")
{
	const std::string file = MeshoptGltf
	(
		{
			AttributeView(TRIANGLE_POSITIONS, TRIANGLE_VERTEX_COUNT, POSITION_BYTES),
			TriangleListView({ 0, 1, 2 }, 2),
		},
		TriangleAccessors(5123)
	);

	GltfImportOptions options = PlainOptions();
	options.m_AreMeshoptViewsDecoded = false;
	ModelAsset model;
	GltfReport report;
	CHECK(!Import(file, model, report, options));
	CHECK(report.m_Error.find(MESHOPT_EXTENSION_NAME) != std::string::npos);
}

TEST_CASE("MeshoptDamagedAndImpossibleViewsAreErrors")
{
	const CompressedView positions =
		AttributeView(TRIANGLE_POSITIONS, TRIANGLE_VERTEX_COUNT, POSITION_BYTES);

	const CompressedView indices = TriangleListView({ 0, 1, 2 }, 2);
	const auto errorOf = [](const std::vector<CompressedView>& views)
	{
		ModelAsset model;
		GltfReport report;
		CHECK(!Import(MeshoptGltf(views, TriangleAccessors(5123)), model, report, PlainOptions()));

		return report.m_Error;
	};

	CompressedView damaged = positions;
	damaged.m_Stream[0] = 0; // the header byte that names the codec and its version
	CHECK(errorOf({ damaged, indices }).find("damaged") != std::string::npos);

	CompressedView withoutStride = positions;
	withoutStride.m_Stride = 0;
	CHECK(errorOf({ positions, indices, withoutStride }).find("does not fit") != std::string::npos);

	// A few bytes that declare 2.56e9 decoded bytes: refused before any memory is taken for them.
	CompressedView huge = positions;
	huge.m_Stride = 256;
	huge.m_Count = 10'000'000;
	static_assert(u64{ 256 } * 10'000'000 > MAX_MESHOPT_DECODED_BYTES);
	CHECK(errorOf({ positions, indices, huge }).find("more bytes") != std::string::npos);
}

TEST_CASE("MeshoptSparseIndicesAreCheckedAfterDecoding")
{
	const f32 movedVertex[3] = { 5.0f, 0.0f, 0.0f };
	const char* const sparse =
		", \"sparse\": { \"count\": 1, \"indices\": { \"bufferView\": 2, \"componentType\": 5123 },"
		" \"values\": { \"bufferView\": 3 } }";
	const auto fileWithSparseIndex = [&](u32 sparseIndex)
	{
		return MeshoptGltf
		(
			{
				AttributeView(TRIANGLE_POSITIONS, TRIANGLE_VERTEX_COUNT, POSITION_BYTES),
				TriangleListView({ 0, 1, 2 }, 2),
				IndexSequenceView({ sparseIndex }, 2, sparseIndex + 1),
				AttributeView(movedVertex, 1, POSITION_BYTES),
			},
			TriangleAccessors(5123, sparse)
		);
	};

	ModelAsset model;
	GltfReport report;
	const bool isImported = Import(fileWithSparseIndex(1), model, report, PlainOptions());
	REQUIRE_MESSAGE(isImported, report.m_Error.c_str());
	CHECK(model.m_Primitives[0].m_Mesh.m_Vertices[1].m_Position[0] == 5.0f);

	// An index far past the three vertices would be written outside the position array.
	CHECK(!Import(fileWithSparseIndex(1000), model, report, PlainOptions()));
	CHECK(report.m_Error.find("sparse") != std::string::npos);

	// 2^62 sparse entries of 4-byte indices and 12-byte values: both byte sizes wrap to 0 in 64 bits, which
	// cgltf_validate accepts. The importer's own range test has to refuse the file before any index is read.
	std::string wrapped = fileWithSparseIndex(1);
	const auto replaceOnce = [&wrapped](const std::string& from, const std::string& to)
	{
		const size_t at = wrapped.find(from);
		REQUIRE(at != std::string::npos);
		wrapped.replace(at, from.size(), to);
	};

	replaceOnce("\"sparse\": { \"count\": 1,", "\"sparse\": { \"count\": 4611686018427387904,");
	replaceOnce
	(
		"\"bufferView\": 2, \"componentType\": 5123",
		"\"bufferView\": 2, \"componentType\": 5125"
	);

	CHECK(!Import(wrapped, model, report, PlainOptions()));
	CHECK(report.m_Error.find("failed validation") != std::string::npos);
}
