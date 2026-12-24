// Source/Render/Tests/GLTFImportTests.cpp
// Host-free tests of the glTF importer. The first tests use a tiny file embedded in this source (always runs). The last test
// walks real models from a local clone of Khronos' glTF-Sample-Assets when the environment variable PRISMLAB_GLTF_SAMPLES names
// its "Models" folder; without it that test only prints a note (the assets are never committed; Tools/Check.py reports it).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif
#include <string>
#include <utility>
#include <vector>

#include "doctest/doctest.h"

#include "Core/TrackingAllocator.h"
#include "Platform/Tests/TestFolders.h"
#include "Render/Cull.h"
#include "Render/GLTFImport.h"
#include "Render/ImageDecode.h"
#include "Render/ModelShowcase.h"

namespace r = render;

namespace
{
	// A 2 x 2 RGBA PNG shared by the vector and allocator-owned output tests.
	constexpr u8 PNG_2X2[] =
	{
		0x89,
		0x50,
		0x4e,
		0x47,
		0x0d,
		0x0a,
		0x1a,
		0x0a,
		0x00,
		0x00,
		0x00,
		0x0d,
		0x49,
		0x48,
		0x44,
		0x52,
		0x00,
		0x00,
		0x00,
		0x02,
		0x00,
		0x00,
		0x00,
		0x02,
		0x08,
		0x06,
		0x00,
		0x00,
		0x00,
		0x72,
		0xb6,
		0x0d,
		0x24,
		0x00,
		0x00,
		0x00,
		0x10,
		0x49,
		0x44,
		0x41,
		0x54,
		0x78,
		0x9c,
		0x63,
		0xf8,
		0xcf,
		0xc0,
		0xf0,
		0x1f,
		0x0a,
		0x21,
		0x14,
		0x00,
		0x45,
		0xcc,
		0x07,
		0xf9,
		0x66,
		0xcb,
		0xff,
		0x39,
		0x00,
		0x00,
		0x00,
		0x00,
		0x49,
		0x45,
		0x4e,
		0x44,
		0xae,
		0x42,
		0x60,
		0x82,
	};

	struct AllocationFailure
	{
		u64 m_Attempts = 0;
		u64 m_FailAt = 0; // zero never matches an allocation attempt
	};

	core::Allocator FailingAllocator(AllocationFailure& failure)
	{
		static const core::AllocatorFunctions FUNCTIONS =
		{
			.m_Allocate = [](void* context, u64 size, u64 alignment) -> void*
			{
				AllocationFailure& state = *static_cast<AllocationFailure*>(context);

				if (++state.m_Attempts == state.m_FailAt)
				{
					return nullptr;
				}

				return core::Allocate(core::HeapAllocator(), size, alignment);
			},
			.m_Resize =
				[](void*, void*, u64, u64, u64) { return false; },
			.m_Free =
				[](void*, void* memory, u64 size, u64 alignment)
			{
				core::Free(core::HeapAllocator(), memory, size, alignment);
			},
		};

		return { .m_Context = &failure, .m_Functions = &FUNCTIONS };
	}

	// Fails one of the importer's own scratch allocations (element alignment) and passes the parser's malloc-aligned ones
	// through: the vendored glTF parser crashes when one of its own allocations fails.
	struct ScratchFailure
	{
		core::Allocator m_Parent;
		u64 m_Attempts = 0;
		u64 m_FailAt = 0; // zero never matches an allocation attempt
	};

	core::Allocator ScratchFailingAllocator(ScratchFailure& failure)
	{
		static const core::AllocatorFunctions FUNCTIONS =
		{
			.m_Allocate = [](void* context, u64 size, u64 alignment) -> void*
			{
				ScratchFailure& state = *static_cast<ScratchFailure*>(context);
				const bool isScratch = alignment < core::MALLOC_ALIGNMENT;

				if (isScratch && ++state.m_Attempts == state.m_FailAt)
				{
					return nullptr;
				}

				return core::Allocate(state.m_Parent, size, alignment);
			},
			.m_Resize =
				[](void*, void*, u64, u64, u64) { return false; },
			.m_Free =
				[](void* context, void* memory, u64 size, u64 alignment)
			{
				core::Free(static_cast<ScratchFailure*>(context)->m_Parent, memory, size, alignment);
			},
		};

		return { .m_Context = &failure, .m_Functions = &FUNCTIONS };
	}

	// One triangle (positions (0,0,0) (1,0,0) (0,1,0), u16 indices) in a base64 buffer; node 0 is at x = 2 and has a child at
	// y = 3
	// with scale 2; the material is a rough red metal with an emissive factor.
	const char* const TRIANGLE_GLTF = R"({
  "asset": { "version": "2.0", "copyright": "Test file, public domain" },
  "scene": 0,
  "scenes": [ { "nodes": [ 0 ] } ],
  "nodes": [
    { "mesh": 0, "translation": [ 2, 0, 0 ], "children": [ 1 ] },
    { "mesh": 0, "translation": [ 0, 3, 0 ], "scale": [ 2, 2, 2 ] }
  ],
  "meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1, "material": 0 } ] } ],
  "materials": [ {
    "name": "red metal",
    "pbrMetallicRoughness": { "baseColorFactor": [ 0.8, 0.1, 0.1, 1 ], "metallicFactor": 0.9, "roughnessFactor": 0.35 },
    "emissiveFactor": [ 0.1, 0.2, 0.3 ]
  } ],
  "buffers": [ { "byteLength": 44,
    "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIAAAA=" } ],
  "bufferViews": [
    { "buffer": 0, "byteOffset": 0, "byteLength": 36, "target": 34962 },
    { "buffer": 0, "byteOffset": 36, "byteLength": 6, "target": 34963 }
  ],
  "accessors": [
    { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
    { "bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR" }
  ]
})";

	bool ImportGLTFText(const char* text, render::ModelAsset& model, render::GLTFReport& report)
	{
		return r::ImportGLTFMemory(reinterpret_cast<const u8*>(text), std::char_traits<char>::length(text), "", model, report);
	}
} // namespace

TEST_CASE("EmbeddedTriangleImportsGeometryMaterialAndHierarchy")
{
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(TRIANGLE_GLTF, model, report));
	CHECK(report.m_Error.empty());
	CHECK(model.m_Copyright == "Test file, public domain");
	// both nodes share one mesh: one primitive, two instances
	REQUIRE(model.m_Primitives.size() == 1);

	REQUIRE(model.m_Instances.size() == 2);
	const render::MeshGeometry& mesh = model.m_Primitives[0].m_Mesh;
	CHECK((mesh.m_Vertices.size() == 3 && mesh.m_Indices.size() == 3));
	CHECK((mesh.m_Vertices[1].m_Position[0] == 1.0f && mesh.m_Vertices[2].m_Position[1] == 1.0f));
	// No normals in the file: computed from the face, the triangle faces +Z.
	CHECK(std::fabs(mesh.m_Vertices[0].m_Normal[2] - 1.0f) < 1e-5f);
	// Row-major affine: translation in column 3. Child: parent translation + (0, 3, 0), scale 2.
	const core::Affine& parent = model.m_Instances[0].m_WorldFromLocal;
	const core::Affine& child = model.m_Instances[1].m_WorldFromLocal;
	CHECK((parent.m_Values[3] == 2.0f && parent.m_Values[0] == 1.0f));
	CHECK((child.m_Values[3] == 2.0f && child.m_Values[7] == 3.0f && child.m_Values[0] == 2.0f && child.m_Values[5] == 2.0f));

	REQUIRE(model.m_Materials.size() == 1);
	const render::ModelMaterial& material = model.m_Materials[0];
	CHECK((material.m_Name == "red metal" && model.m_Primitives[0].m_Material == 0));
	CHECK((material.m_BaseColor[0] == 0.8f && material.m_Metallic == 0.9f && material.m_Roughness == 0.35f));

	CHECK((material.m_Emissive[2] == 0.3f && material.m_AlphaMode == render::AlphaMode::OPAQUE_SURFACE));
	CHECK(model.m_BoundingSphere.m_Radius > 1.0f);
}

// The flag may be set at any moment, here by the first allocation of the import: nothing half built is handed out as a model.
TEST_CASE("AnImportCanceledWhileItRunsFails")
{
	static const core::AllocatorFunctions FUNCTIONS =
	{
		.m_Allocate = [](void* context, u64 size, u64 alignment) -> void*
		{
			static_cast<std::atomic<bool>*>(context)->store(true);

			return core::Allocate(core::HeapAllocator(), size, alignment);
		},
		.m_Resize =
			[](void*, void*, u64, u64, u64) { return false; },
		.m_Free =
			[](void*, void* memory, u64 size, u64 alignment)
		{
			core::Free(core::HeapAllocator(), memory, size, alignment);
		},
	};

	std::atomic<bool> isCanceled{ false };
	render::GLTFImportOptions options;
	options.m_Allocator = { .m_Context = &isCanceled, .m_Functions = &FUNCTIONS };
	options.m_Cancel = &isCanceled;
	render::ModelAsset model;
	render::GLTFReport report;
	const std::string text = TRIANGLE_GLTF;
	CHECK(!r::ImportGLTFMemory(reinterpret_cast<const u8*>(text.data()), text.size(), "", model, report, options));
	CHECK(report.m_Error == "the import was canceled");
	CHECK(model.m_Primitives.empty());
}

TEST_CASE("GLTFImportAndImageDecodeUseThePassedAllocator")
{
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_Name = "gltf" };
	render::GLTFImportOptions options;
	options.m_Allocator = core::TrackingAllocator(tracker);
	render::ModelAsset model;
	render::GLTFReport report;
	const char* text = TRIANGLE_GLTF;
	REQUIRE
	(
		r::ImportGLTFMemory(reinterpret_cast<const u8*>(text), std::char_traits<char>::length(text), "", model, report, options)
	);

	// cgltf's data and the base64 buffer came from it
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount > 0);

	CHECK(core::ReportLeaks(tracker, false) == 0); // and all of it went back

	// A 2x2 RGBA PNG: stb_image's scratch and pixel memory come from the allocator too.

	core::AllocationTracker imageTracker{ .m_Parent = core::HeapAllocator(),
		.m_Name = "stb_image" };

	u32 width = 0;
	u32 height = 0;
	std::vector<u8> rgba;
	REQUIRE(render::DecodeLdrImage(PNG_2X2, sizeof(PNG_2X2), width, height, rgba, core::TrackingAllocator(imageTracker)));

	CHECK((width == 2 && height == 2 && rgba.size() == 16 && rgba[0] == 255 && rgba[5] == 255));
	CHECK(core::GetAllocationStats(imageTracker).m_AllocationCount > 0);
	CHECK(core::ReportLeaks(imageTracker, false) == 0);
}

TEST_CASE("DecodedImageBuffersKeepOnlyTheOutputAndReleaseEveryReplacement")
{
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator() };
	const core::Allocator allocator = core::TrackingAllocator(tracker);
	render::ImageDecodeBuffers pixels;
	u32 width = 0;
	u32 height = 0;
	std::vector<u8> expected;
	REQUIRE(render::DecodeLdrImage(PNG_2X2, sizeof PNG_2X2, width, height, expected, core::HeapAllocator()));

	constexpr u32 RELOAD_COUNT = 3;

	for (u32 reload = 0; reload < RELOAD_COUNT; ++reload)
	{
		REQUIRE(render::DecodeLdrImage(PNG_2X2, sizeof PNG_2X2, width, height, pixels, allocator));
		CHECK((width == 2 && height == 2));
		CHECK(std::equal(pixels.m_Rgba.begin(), pixels.m_Rgba.end(), expected.begin(), expected.end()));
		CHECK(pixels.m_Rgb.empty());
		CHECK(core::GetAllocationStats(tracker).m_LiveCount == 1);
	}

	CHECK_FALSE(render::DecodeLdrImage(nullptr, 0, width, height, pixels, allocator));
	CHECK((width == 0 && height == 0));
	CHECK((pixels.m_Rgba.empty() && pixels.m_Rgb.empty()));
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0);
	render::DestroyImageDecodeBuffers(allocator, pixels);
	render::DestroyImageDecodeBuffers(allocator, pixels);
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == core::GetAllocationStats(tracker).m_FreeCount);
}

TEST_CASE("DecodedImageBuffersReleaseScratchAtEveryFailedAllocation")
{
	AllocationFailure baseline;
	core::AllocationTracker tracker{ .m_Parent = FailingAllocator(baseline) };
	render::ImageDecodeBuffers pixels;
	u32 width = 0;
	u32 height = 0;
	const core::Allocator allocator = core::TrackingAllocator(tracker);
	REQUIRE(render::DecodeLdrImage(PNG_2X2, sizeof PNG_2X2, width, height, pixels, allocator));
	const u64 attemptCount = baseline.m_Attempts;
	render::DestroyImageDecodeBuffers(allocator, pixels);
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0);

	for (u64 failAt = 1; failAt <= attemptCount; ++failAt)
	{
		AllocationFailure failure{ .m_FailAt = failAt };
		core::AllocationTracker failedTracker{ .m_Parent = FailingAllocator(failure) };
		const core::Allocator failing = core::TrackingAllocator(failedTracker);
		const bool isDecoded = render::DecodeLdrImage(PNG_2X2, sizeof PNG_2X2, width, height, pixels, failing);
		CHECK(core::GetAllocationStats(failedTracker).m_FailedCount > 0);

		if (!isDecoded)
		{
			CHECK((width == 0 && height == 0));
			CHECK((pixels.m_Rgba.empty() && pixels.m_Rgb.empty()));
		}

		render::DestroyImageDecodeBuffers(failing, pixels);
		CHECK(core::GetAllocationStats(failedTracker).m_LiveCount == 0);
		CHECK(core::GetAllocationStats(failedTracker).m_AllocationCount == core::GetAllocationStats(failedTracker).m_FreeCount);
	}
}

TEST_CASE("APNGChunkLongerThanTheFileIsRefusedWithoutAskingForThatMemory")
{
	constexpr size_t DATA_CHUNK_LENGTH_OFFSET = 33; // the signature, then IHDR's 25 bytes
	constexpr u64 MODEST_BYTES = u64{ 1 } << 20;
	std::vector<u8> file(PNG_2X2, PNG_2X2 + sizeof PNG_2X2);
	file[DATA_CHUNK_LENGTH_OFFSET] = 0x04; // the data chunk says 64 MiB and the file has a few bytes
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator() };
	const core::Allocator allocator = core::TrackingAllocator(tracker);
	render::ImageDecodeBuffers pixels;
	u32 width = 0;
	u32 height = 0;

	CHECK_FALSE(render::DecodeLdrImage(file.data(), file.size(), width, height, pixels, allocator));
	CHECK(core::GetAllocationStats(tracker).m_PeakBytes < MODEST_BYTES);

	// bytes after the last chunk are not a chunk: such a file still decodes
	std::vector<u8> padded(PNG_2X2, PNG_2X2 + sizeof PNG_2X2);
	padded.insert(padded.end(), 16, u8{ 0xff });
	CHECK(render::DecodeLdrImage(padded.data(), padded.size(), width, height, pixels, allocator));
	render::DestroyImageDecodeBuffers(allocator, pixels);
}

// A 4 x 4 RGBA PNG whose data inflates to `matches` * 258 + 1 zero bytes: one literal, then back references of the longest
// length (one deflate block with the fixed codes, written least significant bit first). The stream ends with its
// Adler-32, which stb_image needs to be there; the chunk checksums are not read.
static std::vector<u8> MakeInflatingPNG(u32 matches)
{
	std::vector<u8> stream = { 0x78, 0x01 };
	u32 bits = 0;
	u32 bitCount = 0;
	const auto put = [&](u32 value, u32 length)
	{
		bits |= value << bitCount;
		bitCount += length;

		while (bitCount >= 8)
		{
			stream.push_back(static_cast<u8>(bits));
			bits >>= 8;
			bitCount -= 8;
		}
	};

	put(1, 1); // the last block
	put(1, 2); // fixed codes
	put(0x0c, 8); // literal 0

	for (u32 i = 0; i < matches; ++i)
	{
		put(0xa3, 8); // length 258
		put(0, 5); // distance 1
	}

	put(0, 7); // end of block
	put(0, 7); // flush the last byte

	// the Adler-32 of that many zeros, most significant byte first
	const u32 adler = (((matches * 258 + 1) % 65521) << 16) | 1;

	for (u32 shift = 32; shift > 0; shift -= 8)
	{
		stream.push_back(static_cast<u8>(adler >> (shift - 8)));
	}

	std::vector<u8> file = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
	const auto addChunk = [&](const char* type, const std::vector<u8>& body)
	{
		const u32 length = static_cast<u32>(body.size());

		for (u32 shift = 32; shift > 0; shift -= 8)
		{
			file.push_back(static_cast<u8>(length >> (shift - 8)));
		}

		file.insert(file.end(), type, type + 4);
		file.insert(file.end(), body.begin(), body.end());
		file.insert(file.end(), 4, u8{ 0 });
	};

	addChunk("IHDR", { 0, 0, 0, 4, 0, 0, 0, 4, 8, 6, 0, 0, 0 });
	addChunk("IDAT", stream);
	addChunk("IEND", {});

	return file;
}

TEST_CASE("APNGThatInflatesFarBeyondItsPictureIsRefused")
{
	constexpr u32 MATCH_COUNT = 1u << 17; // 32 MiB of zeros from some 200 KiB
	constexpr u64 MODEST_BYTES = u64{ 12 } << 20;
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator() };
	const core::Allocator allocator = core::TrackingAllocator(tracker);
	render::ImageDecodeBuffers pixels;
	u32 width = 0;
	u32 height = 0;
	const std::vector<u8> inflating = MakeInflatingPNG(MATCH_COUNT);

	CHECK_FALSE(render::DecodeLdrImage(inflating.data(), inflating.size(), width, height, pixels, allocator));
	CHECK(core::GetAllocationStats(tracker).m_PeakBytes < MODEST_BYTES);

	// some bytes beyond the picture are still read, as before (some writers leave them)
	const std::vector<u8> padded = MakeInflatingPNG(1);
	CHECK(render::DecodeLdrImage(padded.data(), padded.size(), width, height, pixels, allocator));
	CHECK((width == 4 && height == 4));
	render::DestroyImageDecodeBuffers(allocator, pixels);
}

TEST_CASE("PrimitiveImportScratchUsesThePassedAllocatorOnFailureAndReload")
{
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator() };
	ScratchFailure baseline{ .m_Parent = core::TrackingAllocator(tracker) };
	render::GLTFImportOptions options;
	options.m_Allocator = ScratchFailingAllocator(baseline);
	options.m_AreTangentsGenerated = false;
	options.m_IsMeshOptimized = false;
	render::ModelAsset model;
	render::GLTFReport report;
	const u8* bytes = reinterpret_cast<const u8*>(TRIANGLE_GLTF);
	const size_t byteCount = std::strlen(TRIANGLE_GLTF);
	REQUIRE(r::ImportGLTFMemory(bytes, byteCount, "", model, report, options));
	const u64 attemptCount = baseline.m_Attempts;
	CHECK(attemptCount > 0);
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0);

	for (u64 failAt = 1; failAt <= attemptCount; ++failAt)
	{
		core::AllocationTracker failedTracker{ .m_Parent = core::HeapAllocator() };
		ScratchFailure failure{ .m_Parent = core::TrackingAllocator(failedTracker), .m_FailAt = failAt };
		options.m_Allocator = ScratchFailingAllocator(failure);
		MARK_UNUSED(r::ImportGLTFMemory(bytes, byteCount, "", model, report, options));
		CHECK(failure.m_Attempts >= failAt);
		CHECK(core::GetAllocationStats(failedTracker).m_LiveCount == 0);
		CHECK(core::GetAllocationStats(failedTracker).m_AllocationCount == core::GetAllocationStats(failedTracker).m_FreeCount);
	}

	options.m_Allocator = core::TrackingAllocator(tracker);
	REQUIRE(r::ImportGLTFMemory(bytes, byteCount, "", model, report, options));
	CHECK(model.m_Primitives.size() == 1);
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0);
}

TEST_CASE("PunctualLightsImportAsWorldSpaceLights")
{
	// The triangle file plus a sun and a spot, both turned so that their local -Z points down.
	std::string text = TRIANGLE_GLTF;
	const auto replace = [&](const char* from, const char* to)
	{
		const size_t at = text.find(from);
		REQUIRE(at != std::string::npos);
		text.replace(at, std::char_traits<char>::length(from), to);
	};

	replace
	(
		"\"scenes\": [ { \"nodes\": [ 0 ] } ],",
		"\"scenes\": [ { \"nodes\": [ 0, 2, 3 ] } ],"
		"\"extensionsUsed\": [ \"KHR_lights_punctual\" ],"
		"\"extensions\": { \"KHR_lights_punctual\": { \"lights\": ["
		"{ \"type\": \"directional\", \"color\": [ 1, 0.5, 0.25 ], \"intensity\": 3 },"
		"{ \"type\": \"spot\", \"intensity\": 40, \"range\": 12,"
		" \"spot\": { \"innerConeAngle\": 0.2, \"outerConeAngle\": 0.5 } } ] } },"
	);

	replace
	(
		"\"scale\": [ 2, 2, 2 ] }",
		"\"scale\": [ 2, 2, 2 ] },"
		"{ \"rotation\": [ -0.70710678, 0, 0, 0.70710678 ], \"extensions\": { \"KHR_lights_punctual\": { \"light\": 0 } } },"
		"{ \"translation\": [ 0, 5, 1 ], \"rotation\": [ -0.70710678, 0, 0, 0.70710678 ],"
		" \"extensions\": { \"KHR_lights_punctual\": { \"light\": 1 } } }"
	);

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	REQUIRE(model.m_Lights.size() == 2);
	const render::LightRecord& sun = model.m_Lights[0];
	CHECK(sun.m_Type == render::LightType::DIRECTIONAL);
	CHECK(std::fabs(sun.m_Direction.y + 1.0f) < 1e-4f);
	CHECK(std::fabs(sun.m_Direction.x) < 1e-4f);
	CHECK(std::fabs(sun.m_Direction.z) < 1e-4f);
	CHECK((sun.m_Intensity == 3.0f && sun.m_Color[1] == 0.5f));
	CHECK(sun.m_CastsShadow);
	const render::LightRecord& spot = model.m_Lights[1];
	CHECK(spot.m_Type == render::LightType::SPOT);
	CHECK((std::fabs(spot.m_Position.y - 5.0f) < 1e-4f && std::fabs(spot.m_Position.z - 1.0f) < 1e-4f));

	CHECK(std::fabs(spot.m_Direction.y + 1.0f) < 1e-4f);
	CHECK((spot.m_Range == 12.0f && spot.m_InnerConeAngle == 0.2f && spot.m_OuterConeAngle == 0.5f));

	CHECK(!spot.m_CastsShadow);
	CHECK(model.m_Instances.size() == 2); // lights add no geometry
}

TEST_CASE("BrokenInputIsAnErrorNotACrash")
{
	render::ModelAsset model;
	render::GLTFReport report;
	CHECK(!ImportGLTFText("this is not glTF", model, report));
	CHECK(!report.m_Error.empty());
	CHECK(!render::ImportGLTFFile("no/such/file.glb", model, report));
	CHECK(report.m_Error.find("cannot read") != std::string::npos);
	// Valid JSON, but no mesh in the scene.
	CHECK(!ImportGLTFText(R"({ "asset": { "version": "2.0" }, "scenes": [ { } ], "scene": 0 })", model, report));
}

// --- Malformed and hostile input -------------------------------------------------------------------------------------------
// Each test below holds a small hand-written file that a real exporter or a downloaded asset can produce, and checks that the
// importer refuses it, or skips the broken part with a warning, instead of drawing garbage or crashing.

namespace
{
	// Replaces the first `from` in `text` by `to`; a missing `from` is a broken test, not a passing one.
	void ReplaceOnce(std::string& text, const char* from, const char* to)
	{
		const size_t at = text.find(from);
		REQUIRE(at != std::string::npos);
		text.replace(at, std::char_traits<char>::length(from), to);
	}

	bool HasWarningContaining(const render::GLTFReport& report, const char* part)
	{
		return std::any_of
		(
			report.m_Warnings.begin(),
			report.m_Warnings.end(),
			[&](const std::string& warning)
			{
				return warning.find(part) != std::string::npos;
			}
		);
	}

	// A 1x1 RGBA PNG (one orange pixel), as a data URI and as bytes.
	const char* const ONE_PIXEL_PNG_BASE64 =
		"iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGM4kWL0HwAFtAJeHzr7ywAAAABJRU5ErkJggg==";

	const u8 ONE_PIXEL_PNG[] =
	{
		0x89,
		0x50,
		0x4E,
		0x47,
		0x0D,
		0x0A,
		0x1A,
		0x0A,
		0x00,
		0x00,
		0x00,
		0x0D,
		0x49,
		0x48,
		0x44,
		0x52,
		0x00,
		0x00,
		0x00,
		0x01,
		0x00,
		0x00,
		0x00,
		0x01,
		0x08,
		0x06,
		0x00,
		0x00,
		0x00,
		0x1F,
		0x15,
		0xC4,
		0x89,
		0x00,
		0x00,
		0x00,
		0x0D,
		0x49,
		0x44,
		0x41,
		0x54,
		0x78,
		0x9C,
		0x63,
		0x38,
		0x91,
		0x62,
		0xF4,
		0x1F,
		0x00,
		0x05,
		0xB4,
		0x02,
		0x5E,
		0x1F,
		0x3A,
		0xFB,
		0xCB,
		0x00,
		0x00,
		0x00,
		0x00,
		0x49,
		0x45,
		0x4E,
		0x44,
		0xAE,
		0x42,
		0x60,
		0x82,
	};

	// The triangle file with one textured material whose base colour image is `imageJson` (one entry of "images").
	std::string TriangleWithImage(const char* imageJson)
	{
		std::string text = TRIANGLE_GLTF;
		ReplaceOnce
		(
			text,
			"\"emissiveFactor\": [ 0.1, 0.2, 0.3 ]",
			"\"emissiveFactor\": [ 0.1, 0.2, 0.3 ], \"emissiveTexture\": { \"index\": 0 }"
		);

		std::string images = std::string("\"textures\": [ { \"source\": 0 } ], \"images\": [ ") + imageJson + " ],";
		ReplaceOnce(text, "\"buffers\":", (images + "\"buffers\":").c_str());

		return text;
	}
} // namespace

TEST_CASE("RequiredExtensionWeDoNotImplementIsAnError")
{
	// With KHR_draco_mesh_compression the geometry is in a Draco stream. The specification says a loader that does not
	// implement a required extension must refuse the file, and the message names the extension.
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"\"scene\": 0,",
		"\"scene\": 0, \"extensionsUsed\": [ \"KHR_draco_mesh_compression\" ], "
		"\"extensionsRequired\": [ \"KHR_draco_mesh_compression\" ],"
	);

	render::ModelAsset model;
	render::GLTFReport report;
	CHECK(!ImportGLTFText(text.c_str(), model, report));
	CHECK(report.m_Error.find("KHR_draco_mesh_compression") != std::string::npos);

	// A required extension we do implement is fine.
	text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"\"scene\": 0,",
		"\"scene\": 0, \"extensionsUsed\": [ \"KHR_texture_transform\" ], "
		"\"extensionsRequired\": [ \"KHR_texture_transform\" ],"
	);

	CHECK(ImportGLTFText(text.c_str(), model, report));

	// Transmission and volume are read by the importer, so a file that requires them is not refused.
	text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"\"scene\": 0,",
		"\"scene\": 0, \"extensionsUsed\": [ \"KHR_materials_transmission\", \"KHR_materials_volume\" ], "
		"\"extensionsRequired\": [ \"KHR_materials_transmission\", \"KHR_materials_volume\" ],"
	);

	CHECK(ImportGLTFText(text.c_str(), model, report));
}

TEST_CASE("AccessorWhoseBufferHasNoDataSkipsThePrimitive")
{
	// A buffer without a URI in a .gltf has no bytes (an EXT_meshopt_compression fallback buffer looks like this): the
	// positions
	// cannot be read, so the primitive is skipped with a warning instead of importing as a zero-sized, invisible mesh.
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"\"uri\": \"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIAAAA=\" }",
		"\"name\": \"no data\" }"
	);

	render::ModelAsset model;
	render::GLTFReport report;
	CHECK(!ImportGLTFText(text.c_str(), model, report)); // the only primitive is gone: no mesh left
	CHECK(HasWarningContaining(report, "could not be read"));
}

TEST_CASE("HugeAccessorCountInABufferWithoutDataSkipsThePrimitive")
{
	// A buffer without bytes may declare any length, so a count that fits it is bounded by nothing in the file: sizing
	// the vertex array by it would run out of memory.
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"\"uri\": \"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIAAAA=\" }",
		"\"name\": \"no data\" }"
	);

	ReplaceOnce(text, "\"byteLength\": 44,", "\"byteLength\": 12000000000000000,");
	ReplaceOnce(text, "\"byteLength\": 36,", "\"byteLength\": 12000000000000000,");
	ReplaceOnce(text, "\"count\": 3, \"type\": \"VEC3\"", "\"count\": 1000000000000000, \"type\": \"VEC3\"");

	render::ModelAsset model;
	render::GLTFReport report;
	CHECK(!ImportGLTFText(text.c_str(), model, report));
	CHECK(HasWarningContaining(report, "could not be read"));
}

TEST_CASE("AZeroFilledAccessorIsBoundedWellBelowTheVertexBudget")
{
	// An accessor without a buffer view takes no bytes of the file, so a few hundred of them may name any count: the largest
	// one that is read is 2^20 elements.
	const auto document = [](u32 count)
	{
		return R"({
			"asset": { "version": "2.0" },
			"accessors": [ { "componentType": 5126, "count": )" +
			std::to_string(count) + R"(, "type": "VEC3" } ],
			"meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 } } ] } ],
			"nodes": [ { "mesh": 0 } ],
			"scenes": [ { "nodes": [ 0 ] } ],
			"scene": 0
		})";
	};

	const render::GLTFImportOptions options{ .m_IsMeshOptimized = false }; // keeps the run quick

	for (const u32 count : { 1u << 20, 1u << 21 })
	{
		INFO("elements ", count);
		const std::string text = document(count);
		const u8* const bytes = reinterpret_cast<const u8*>(text.data());
		render::ModelAsset model;
		render::GLTFReport report;
		const bool isImported = render::ImportGLTFMemory(bytes, text.size(), "", model, report, options);
		const bool isWithinTheLimit = count == 1u << 20;
		CHECK(isImported == isWithinTheLimit);
		CHECK(HasWarningContaining(report, "could not be read") == !isWithinTheLimit);
	}
}

TEST_CASE("PrimitivesThatTogetherPassTheVertexBudgetAreRefused")
{
	// Each zero-filled POSITION accessor is individually count-backed, but 65 uses together exceed the import budget.
	constexpr u32 PRIMITIVE_COUNT = 65;
	std::string primitives;

	for (u32 i = 0; i < PRIMITIVE_COUNT; ++i)
	{
		primitives += i == 0 ? "" : ",";
		primitives += R"({ "attributes": { "POSITION": 0 } })";
	}

	const std::string text = R"({
		"asset": { "version": "2.0" },
		"accessors": [ { "componentType": 5126, "count": 1048576, "type": "VEC3" } ],
		"meshes": [ { "primitives": [ )" +
		primitives + R"( ] } ],
		"nodes": [ { "mesh": 0 } ],
		"scenes": [ { "nodes": [ 0 ] } ],
		"scene": 0
	})";
	render::ModelAsset model;
	render::GLTFReport report;

	CHECK_FALSE(ImportGLTFText(text.c_str(), model, report));
	CHECK(report.m_Error.find("too many vertices") != std::string::npos);
	CHECK(model.m_Primitives.empty());
}

TEST_CASE("TheVerticesFlatNormalsMayAddCountInTheVertexBudget")
{
	// Three vertices and a million indices, used by 65 primitives without normals: flat normals may need a vertex for each of
	// the 68 million corners.
	constexpr u32 INDEX_COUNT = 1u << 20;
	constexpr u32 POSITION_BYTES = 3 * 3 * sizeof(f32);
	constexpr u32 PRIMITIVE_COUNT = 65;
	const std::string byteLength = std::to_string(POSITION_BYTES + INDEX_COUNT);
	std::string primitives;

	for (u32 i = 0; i < PRIMITIVE_COUNT; ++i)
	{
		primitives += i == 0 ? "" : ",";
		primitives += R"({ "attributes": { "POSITION": 0 }, "indices": 1 })";
	}

	// zero bytes in base64: three to every group "AAAA"
	const std::string zeros((POSITION_BYTES + INDEX_COUNT + 2) / 3 * 4, 'A');
	const std::string text = R"({
		"asset": { "version": "2.0" },
		"buffers": [ { "byteLength": )" +
		byteLength + R"(, "uri": "data:application/octet-stream;base64,)" + zeros + R"(" } ],
		"bufferViews": [ { "buffer": 0, "byteLength": )" +
		byteLength + R"( } ],
		"accessors": [
			{ "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3" },
			{ "bufferView": 0, "byteOffset": )" +
		std::to_string(POSITION_BYTES) + R"(, "componentType": 5121, "count": )" +
		std::to_string(INDEX_COUNT) +
		R"(, "type": "SCALAR" }
		],
		"meshes": [ { "primitives": [ )" +
		primitives + R"( ] } ],
		"nodes": [ { "mesh": 0 } ],
		"scenes": [ { "nodes": [ 0 ] } ],
		"scene": 0
	})";
	render::ModelAsset model;
	render::GLTFReport report;

	const u8* const bytes = reinterpret_cast<const u8*>(text.data());
	const render::GLTFImportOptions options{ .m_IsMeshOptimized = false }; // keeps a wrong answer quick

	CHECK_FALSE(render::ImportGLTFMemory(bytes, text.size(), "", model, report, options));
	CHECK(report.m_Error.find("too many vertices") != std::string::npos);
	CHECK(model.m_Primitives.empty());
}

// A buffer's length is only a number in the file: memory of that size must not be asked for when the data is shorter.
TEST_CASE("ABufferShorterThanItsStatedLengthIsRefusedWithoutAskingForThatMemory")
{
	constexpr u64 STATED_BYTES = 64 * 1024 * 1024;
	constexpr u64 LARGEST_EXPECTED_BYTES = 1024 * 1024;
	const std::string statedLength = "\"byteLength\": " + std::to_string(STATED_BYTES) + ",";
	const std::filesystem::path root = platform_test::MakeUniqueTemporaryFolder("prismlab_short_gltf_buffer_test");
	std::filesystem::create_directories(root);
	std::ofstream(root / "short.bin", std::ios::binary) << "only a few bytes";

	std::string embedded = TRIANGLE_GLTF;
	ReplaceOnce(embedded, "\"byteLength\": 44,", statedLength.c_str());
	std::string external = embedded;
	ReplaceOnce
	(
		external,
		"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIAAAA=",
		"short.bin"
	);

	for (const std::string& text : { embedded, external })
	{
		const char* expectedError = "a buffer of the glTF file could not be loaded";

		if (text == external)
		{
			expectedError = "a buffer file ('short.bin') is shorter than the glTF file says";
		}

		core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_IsThreadSafe = true };
		render::GLTFImportOptions options;
		options.m_Allocator = core::TrackingAllocator(tracker);
		render::ModelAsset model;
		render::GLTFReport report;
		const std::string directory = root.string();

		CHECK(!render::ImportGLTFMemory
		(
			reinterpret_cast<const u8*>(text.data()),
			text.size(),
			directory.c_str(),
			model,
			report,
			options
		));

		CHECK(report.m_Error == expectedError);
		CHECK(core::GetAllocationStats(tracker).m_PeakBytes < LARGEST_EXPECTED_BYTES);
	}

	std::error_code error;
	std::filesystem::remove(root / "short.bin", error);
	std::filesystem::remove(root, error);
}

TEST_CASE("AccessorCountThatWrapsTheByteRangeFailsTheImport")
{
	// 2^62 positions of 12 bytes: the last byte's offset wraps to 0 in 64 bits, which an unchecked range test accepts.
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce(text, "\"count\": 3, \"type\": \"VEC3\"", "\"count\": 4611686018427387904, \"type\": \"VEC3\"");

	render::ModelAsset model;
	render::GLTFReport report;
	CHECK(!ImportGLTFText(text.c_str(), model, report));
	CHECK(report.m_Error.find("failed validation") != std::string::npos);
}

TEST_CASE("AccessorDataNotAlignedToItsComponentSizeFailsTheImport")
{
	// 16-bit indices at an odd offset, float positions 2 bytes off, and a stride that leaves every second float off
	const std::pair<const char*, const char*> replacements[] =
	{
		{ R"("byteOffset": 36)", R"("byteOffset": 37)" },
		{ R"("bufferView": 0, "componentType")", R"("bufferView": 0, "byteOffset": 2, "componentType")" },
		{ R"("byteLength": 36, "target": 34962)", R"("byteLength": 36, "byteStride": 14, "target": 34962)" },
	};

	for (const auto& [from, to] : replacements)
	{
		INFO("replaced ", from, " by ", to);
		std::string text = TRIANGLE_GLTF;
		ReplaceOnce(text, from, to);
		render::ModelAsset model;
		render::GLTFReport report;
		CHECK(!ImportGLTFText(text.c_str(), model, report));
		CHECK(!report.m_Error.empty());
	}
}

TEST_CASE("SparseValuesOverAnInterleavedViewAreReadTightlyPacked")
{
	// Positions over a view with a byte stride of 16, all three replaced by sparse values, which the format packs tightly
	// whatever the stride of the view below. The 96 bytes: 44 zeros for that view, the u16 indices 0 1 2 at 44, the floats
	// 1 2 3, 4 5 6, 7 8 10 at 52, then 8 zero bytes, so that a reader stepping by the stride stays inside the buffer.
	const char* const text = R"({
"asset": { "version": "2.0" },
"scene": 0,
"scenes": [ { "nodes": [ 0 ] } ],
"nodes": [ { "mesh": 0 } ],
"meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 } } ] } ],
"buffers": [ { "byteLength": 96, "uri": "data:application/octet-stream;base64,)"
							 "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAEAAgAAAAAAgD8AAABAAABAQAAAgEAA"
							 R"(AKBAAADAQAAA4EAAAABBAAAgQQAAAAAAAAAA" } ],
"bufferViews": [
{ "buffer": 0, "byteOffset": 0, "byteLength": 44, "byteStride": 16 },
{ "buffer": 0, "byteOffset": 44, "byteLength": 6 },
{ "buffer": 0, "byteOffset": 52, "byteLength": 36 }
],
"accessors": [ {
"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
"sparse": { "count": 3, "indices": { "bufferView": 1, "componentType": 5123 }, "values": { "bufferView": 2 } }
} ]
})";

	render::GLTFImportOptions options;
	options.m_IsMeshOptimized = false;
	render::ModelAsset model;
	render::GLTFReport report;
	const u8* bytes = reinterpret_cast<const u8*>(text);
	REQUIRE(r::ImportGLTFMemory(bytes, std::strlen(text), "", model, report, options));
	REQUIRE(model.m_Primitives.size() == 1);
	const render::MeshGeometry& mesh = model.m_Primitives[0].m_Mesh;
	REQUIRE(mesh.m_Vertices.size() == 3);
	const f32 expected[3][3] =
	{
		{ 1.0f, 2.0f, 3.0f },
		{ 4.0f, 5.0f, 6.0f },
		{ 7.0f, 8.0f, 10.0f },
	};

	for (u32 vertex = 0; vertex < 3; ++vertex)
	{
		for (u32 axis = 0; axis < 3; ++axis)
		{
			INFO("vertex ", vertex, " axis ", axis);
			CHECK(mesh.m_Vertices[vertex].m_Position[axis] == expected[vertex][axis]);
		}
	}
}

TEST_CASE("LongNodeChainImportsInOrder")
{
	// Each node is the only child of the one before: an importer that recurses per node runs out of call stack.
	constexpr u32 CHAIN_LENGTH = 20000;
	std::string nodes;

	for (u32 i = 0; i + 1 < CHAIN_LENGTH; ++i)
	{
		nodes += "{ \"children\": [ " + std::to_string(i + 1) + " ] }, ";
	}

	nodes += "{ \"mesh\": 0 } ],";
	std::string text = TRIANGLE_GLTF;
	const size_t begin = text.find("\"nodes\": [\n");
	const size_t end = text.find("\"meshes\"");
	REQUIRE((begin != std::string::npos && end != std::string::npos));
	text.replace(begin, end - begin, "\"nodes\": [ " + nodes + "\n  ");
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	REQUIRE(model.m_Nodes.size() == CHAIN_LENGTH);
	CHECK(model.m_Nodes[CHAIN_LENGTH - 1].m_Parent == CHAIN_LENGTH - 2);
	REQUIRE(model.m_Instances.size() == 1);
	CHECK(model.m_Instances[0].m_Node == CHAIN_LENGTH - 1);
}

TEST_CASE("ImageUsedAsColourAndDataGetsALinearCopyForTheDataSlots")
{
	// One image as the emissive colour (sRGB) and as the occlusion and normal maps (linear): the data slots must not read
	// it as sRGB, so they point at one linear copy of it.
	std::string text =
		TriangleWithImage((std::string("{ \"uri\": \"data:image/png;base64,") + ONE_PIXEL_PNG_BASE64 + "\" }").c_str());

	ReplaceOnce
	(
		text,
		"\"emissiveTexture\": { \"index\": 0 }",
		"\"emissiveTexture\": { \"index\": 0 }, \"occlusionTexture\": { \"index\": 0 }, \"normalTexture\": { \"index\": 0 }"
	);

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	REQUIRE(model.m_Materials.size() == 1);
	const render::ModelMaterial& material = model.m_Materials[0];
	const u32 colorImage = material.m_EmissiveTexture.m_Image;
	const u32 dataImage = material.m_OcclusionTexture.m_Image;
	REQUIRE((colorImage < model.m_Images.size() && dataImage < model.m_Images.size()));
	CHECK(model.m_Images[colorImage].m_IsSrgb);
	CHECK(!model.m_Images[dataImage].m_IsSrgb);
	// one copy, however many data slots read it
	CHECK(material.m_NormalTexture.m_Image == dataImage);

	CHECK(model.m_Images.size() == 2);
	CHECK((model.m_Images[dataImage].m_Width == 1 && model.m_Images[dataImage].m_Height == 1));
	CHECK(model.m_Images[dataImage].m_Rgba == model.m_Images[colorImage].m_Rgba);
	CHECK(report.m_Warnings.empty());
}

TEST_CASE("SpecularStrengthSharesTheSpecularColourImage")
{
	// KHR_materials_specular often keeps the strength in the alpha of the colour image. sRGB leaves alpha as stored, so no
	// copy is needed.
	std::string text =
		TriangleWithImage((std::string("{ \"uri\": \"data:image/png;base64,") + ONE_PIXEL_PNG_BASE64 + "\" }").c_str());

	ReplaceOnce
	(
		text,
		"\"emissiveTexture\": { \"index\": 0 }",
		"\"extensions\": { \"KHR_materials_specular\": { \"specularTexture\": { \"index\": 0 },"
		" \"specularColorTexture\": { \"index\": 0 } } }"
	);

	ReplaceOnce(text, "\"scene\": 0,", "\"scene\": 0, \"extensionsUsed\": [ \"KHR_materials_specular\" ],");

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	REQUIRE((model.m_Materials.size() == 1 && model.m_Images.size() == 1));
	CHECK(model.m_Images[0].m_IsSrgb);
	CHECK(model.m_Materials[0].m_SpecularTexture.m_Image == 0);
	CHECK(model.m_Materials[0].m_SpecularColorTexture.m_Image == 0);
}

// EXT_mesh_gpu_instancing: one node stands for many copies of its mesh. Without the copies the picture lacks most of the scene.
TEST_CASE("IgnoredGPUInstancesAreReported")
{
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"\"mesh\": 0",
		"\"mesh\": 0, \"extensions\": { \"EXT_mesh_gpu_instancing\": { \"attributes\": { \"TRANSLATION\": 0 } } }"
	);

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	CHECK(model.m_Instances.size() == 2);
	CHECK(HasWarningContaining(report, "EXT_mesh_gpu_instancing"));
	CHECK(report.m_Warnings.size() == 1);
}

TEST_CASE("DataURIImageMustBeBase64")
{
	// "data:image/png,<bytes>" (percent-encoded, no ";base64") is legal in a URI but not what glTF writers produce; it is
	// refused by name instead of being decoded as base64.
	const std::string text =
		TriangleWithImage((std::string("{ \"uri\": \"data:image/png,") + ONE_PIXEL_PNG_BASE64 + "\" }").c_str());

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	CHECK(model.m_Images[0].m_Rgba.empty());
	CHECK(HasWarningContaining(report, "base64"));

	// Unpadded base64 (length 4k+2) still decodes to the whole image.
	std::string unpadded = ONE_PIXEL_PNG_BASE64;
	unpadded.resize(unpadded.find('='));
	const std::string unpaddedText =
		TriangleWithImage((std::string("{ \"uri\": \"data:image/png;base64,") + unpadded + "\" }").c_str());

	REQUIRE(ImportGLTFText(unpaddedText.c_str(), model, report));
	CHECK((model.m_Images[0].m_Width == 1 && model.m_Images[0].m_Rgba.size() == 4));
}

TEST_CASE("AMissingImageFileIsNamedAsMissingNotAsUndecodable")
{
	const std::string text = TriangleWithImage("{ \"uri\": \"textures/not%20there.png\" }");
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	CHECK(model.m_Images[0].m_Rgba.empty());
	CHECK(HasWarningContaining(report, "'textures/not there.png'"));
	CHECK_FALSE(HasWarningContaining(report, "could not be decoded"));
}

TEST_CASE("ImageLargerThanTheDecodeLimitIsRefusedBeforeDecoding")
{
	// A 57-byte PNG header that declares 9000 x 9000 pixels (324 MB of RGBA): refused from its header, before any memory is
	// asked for. Images decode in parallel, so without a cap a small file can ask for gigabytes at once.
	const std::string text =
		TriangleWithImage("{ \"uri\": \"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAIygAACMoCAYAAABt1XK6AAAAAElFTkSuQmCC\" }"
		);

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	CHECK(model.m_Images[0].m_Rgba.empty());
	CHECK(HasWarningContaining(report, "larger than"));
}

// a 1 x 1 RGBA picture: 4 bytes of pixels
constexpr const char* ONE_PIXEL_IMAGE =
	R"({ "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mM4)"
	R"(kWLkAAAE9QGfW5DkLAAAAABJRU5ErkJggg==" })";

// a sheen colour and roughness that name the textures 0 and 1, so the importer packs them
constexpr const char* SHEEN_OF_BOTH_TEXTURES =
	R"("extensions": { "KHR_materials_sheen": )"
	R"({ "sheenColorTexture": { "index": 0 }, "sheenRoughnessTexture": { "index": 1 } } })";

TEST_CASE("MaterialsSharingAPairOfTexturesShareOnePackedImage")
{
	const std::string image = ONE_PIXEL_IMAGE;
	const std::string images = image + ", " + image;
	std::string text = TriangleWithImage(images.c_str());

	ReplaceOnce(text, "\"textures\": [ { \"source\": 0 } ]", "\"textures\": [ { \"source\": 0 }, { \"source\": 1 } ]");
	ReplaceOnce(text, "\"emissiveTexture\": { \"index\": 0 }", SHEEN_OF_BOTH_TEXTURES);
	ReplaceOnce(text, "\"materials\": [ {", (std::string("\"materials\": [ { ") + SHEEN_OF_BOTH_TEXTURES + " }, {").c_str());
	ReplaceOnce(text, "\"scene\": 0,", "\"scene\": 0, \"extensionsUsed\": [ \"KHR_materials_sheen\" ],");

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	REQUIRE((model.m_Materials.size() == 2 && model.m_Images.size() == 3));
	CHECK(model.m_Materials[0].m_SheenTexture.m_Image == 2);
	CHECK(model.m_Materials[1].m_SheenTexture.m_Image == 2);
	CHECK(model.m_Images[2].m_Rgba.size() == 4);
}

TEST_CASE("AFileWhoseImagesNeedMoreMemoryThanTheBudgetIsRefused")
{
	const std::string image = ONE_PIXEL_IMAGE;
	const std::string three = image + ", " + image + ", " + image; // three 1 x 1 pictures: 12 bytes
	std::string packed = TriangleWithImage((image + ", " + image).c_str()); // two, and the image packed from them: 12 bytes

	ReplaceOnce(packed, "\"textures\": [ { \"source\": 0 } ]", "\"textures\": [ { \"source\": 0 }, { \"source\": 1 } ]");
	ReplaceOnce(packed, "\"emissiveTexture\": { \"index\": 0 }", SHEEN_OF_BOTH_TEXTURES);
	ReplaceOnce(packed, "\"scene\": 0,", "\"scene\": 0, \"extensionsUsed\": [ \"KHR_materials_sheen\" ],");

	for (const std::string& text : { TriangleWithImage(three.c_str()), packed })
	{
		render::GLTFImportOptions options{ .m_MaxImageBytes = 11 };
		const u8* bytes = reinterpret_cast<const u8*>(text.c_str());
		render::ModelAsset refused;
		render::GLTFReport report;

		CHECK_FALSE(r::ImportGLTFMemory(bytes, text.size(), "", refused, report, options));
		CHECK(report.m_Error.find("memory") != std::string::npos);

		options.m_MaxImageBytes = 12;
		render::ModelAsset model;
		CHECK(r::ImportGLTFMemory(bytes, text.size(), "", model, report, options));
		CHECK(model.m_Images.size() == 3);
	}
}

TEST_CASE("PackedImageOfAWideAndATallTextureStaysWithinTheDecodeLimit")
{
	// A 16384 x 1 grey PNG (value 200) as the sheen colour and a 1 x 4097 grey and alpha PNG (alpha 64) as the sheen
	// roughness. Each is far below the decode limit, but the larger width times the larger height of the two is above it.
	std::string text = TriangleWithImage
	(
		"{ \"uri\": \"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAQAAAAAABCAAAAAAD9OmEAAAAKElEQVR42u3BIQEAAAACIP8v"
		"c5YzLEAKAAAAAAAAAAAAAAAAAAAA3A0G+gLvxGs6qgAAAABJRU5ErkJggg==\" }, "
		"{ \"uri\": \"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAABABCAQAAADSwpDMAAAAJ0lEQVR42u3CMQ0AAAwDoN5V"
		"Vf+qZmMHhHRRVVVVVVVVVVVVVVXfP+JloIfuXm3uAAAAAElFTkSuQmCC\" }"
	);

	ReplaceOnce(text, "\"textures\": [ { \"source\": 0 } ]", "\"textures\": [ { \"source\": 0 }, { \"source\": 1 } ]");

	ReplaceOnce
	(
		text,
		"\"emissiveTexture\": { \"index\": 0 }",
		"\"extensions\": { \"KHR_materials_sheen\": { \"sheenColorTexture\": { \"index\": 0 },"
		" \"sheenRoughnessTexture\": { \"index\": 1 } } }"
	);

	ReplaceOnce(text, "\"scene\": 0,", "\"scene\": 0, \"extensionsUsed\": [ \"KHR_materials_sheen\" ],");

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	REQUIRE((model.m_Materials.size() == 1 && model.m_Images.size() == 3));
	CHECK((model.m_Images[0].m_Width == 16384 && model.m_Images[1].m_Height == 4097));

	for (const render::ModelImage& image : model.m_Images)
	{
		CHECK(u64{ image.m_Width } * image.m_Height <= render::MAX_DECODED_IMAGE_PIXELS);
		CHECK(image.m_Rgba.size() == size_t{ image.m_Width } * image.m_Height * 4);
	}

	const render::ModelImage& packed = model.m_Images[model.m_Materials[0].m_SheenTexture.m_Image];
	REQUIRE(packed.m_Rgba.size() >= 4);
	CHECK((packed.m_Rgba[0] == 200 && packed.m_Rgba[3] == 64));
	CHECK(HasWarningContaining(report, "scaled down"));
}

// A .gltf that was copied without its .bin file, or to a system that tells Mesh.bin from mesh.bin.
TEST_CASE("AMissingBufferFileIsNamed")
{
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIAAAA=",
		"No%20such%20mesh.bin"
	);

	const std::string directory = std::filesystem::temp_directory_path().string();
	render::ModelAsset model;
	render::GLTFReport report;

	CHECK(!render::ImportGLTFMemory(reinterpret_cast<const u8*>(text.data()), text.size(), directory.c_str(), model, report));

	CHECK(report.m_Error == "a buffer file ('No such mesh.bin') was not found or could not be read");
}

TEST_CASE("ImageURIOutsideTheModelFolderIsRefused")
{
	// model/scene.gltf names "../secret.png": a downloaded file must not make the importer read files outside its own folder
	// (on Windows a "//host/share" path would even open a network connection with the user's credentials).
#ifdef _WIN32
	const int processId = _getpid();
#else
	const int processId = getpid();
#endif
	const std::filesystem::path root = std::filesystem::temp_directory_path() /
		("prismlab_gltf_uri_test_" + std::to_string(processId) + "_" +
		 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

	struct TemporaryFolder
	{
		std::filesystem::path m_Path;

		~TemporaryFolder()
		{
			std::error_code error;
			std::filesystem::remove_all(m_Path, error);
		}
	};

	const TemporaryFolder temporaryFolder{ .m_Path = root };
	std::error_code error;
	const bool directoriesCreated = std::filesystem::create_directories(root / "model", error);
	CHECK(directoriesCreated);
	const auto writeFile = [](const std::filesystem::path& path, const void* bytes, size_t size)
	{
		std::FILE* file = std::fopen(path.string().c_str(), "wb");
		REQUIRE(file != nullptr);
		std::fwrite(bytes, 1, size, file);
		std::fclose(file);
	};

	writeFile(root / "secret.png", ONE_PIXEL_PNG, sizeof ONE_PIXEL_PNG);
	writeFile(root / "model" / "inside.png", ONE_PIXEL_PNG, sizeof ONE_PIXEL_PNG);
	const char* const URIS[] = { "../secret.png",
		"inside.png",
		"sub/../inside.png",
		"%2E%2E/secret.png" };

	const bool IS_INSIDE[] = { false, true, true, false };

	for (u32 i = 0; i < 4; ++i)
	{
		const std::string text = TriangleWithImage((std::string("{ \"uri\": \"") + URIS[i] + "\" }").c_str());

		const std::filesystem::path gltfPath = root / "model" / "scene.gltf";
		writeFile(gltfPath, text.data(), text.size());
		render::ModelAsset model;
		render::GLTFReport report;
		REQUIRE(render::ImportGLTFFile(gltfPath.string().c_str(), model, report));
		CHECK_MESSAGE(model.m_Images[0].m_Rgba.empty() != IS_INSIDE[i], URIS[i]);
		CHECK_MESSAGE(HasWarningContaining(report, "outside the model's folder") != IS_INSIDE[i], URIS[i]);
	}

	// A buffer URI is held to the same rule: the whole import fails, as for any buffer that cannot be loaded.
	writeFile(root / "secret.bin", ONE_PIXEL_PNG, sizeof ONE_PIXEL_PNG);
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"\"buffers\": [ { \"byteLength\": 44,",
		"\"buffers\": [ { \"byteLength\": 44, \"uri\": \"../secret.bin\" }, { \"byteLength\": 44,"
	);

	const std::filesystem::path gltfPath = root / "model" / "buffer.gltf";
	writeFile(gltfPath, text.data(), text.size());
	render::ModelAsset model;
	render::GLTFReport report;
	CHECK(!render::ImportGLTFFile(gltfPath.string().c_str(), model, report));
	// Importing memory with a directory lacking a trailing separator resolves buffers and images inside it.
	constexpr u32 BUFFER_BYTES = 44;
	const u8 buffer[BUFFER_BYTES] = {};
	writeFile(root / "model" / "inside.bin", buffer, sizeof buffer);
	std::string insideText = TriangleWithImage("{ \"uri\": \"inside.png\" }");
	const size_t uriBegin = insideText.find("data:application/octet-stream");
	REQUIRE(uriBegin != std::string::npos);
	const size_t uriEnd = insideText.find('"', uriBegin);
	insideText.replace(uriBegin, uriEnd - uriBegin, "inside.bin");

	render::ModelAsset insideModel;
	render::GLTFReport insideReport;
	const std::string directory = (root / "model").string();
	CHECK(render::ImportGLTFMemory
	(
		reinterpret_cast<const u8*>(insideText.data()),
		insideText.size(),
		directory.c_str(),
		insideModel,
		insideReport
	));

	REQUIRE(insideModel.m_Images.size() == 1);
	CHECK_FALSE(insideModel.m_Images[0].m_Rgba.empty());
}

TEST_CASE("MissingNormalsAreFlatAndTheTangentsOfTheFileAreDropped")
{
	// Two faces in the plane z = 0 and one in the plane y = 0 share the edge along x. The file has no normals, so glTF asks for
	// flat ones: each corner has the normal of its own face, and the shared edge is hard. The second UV set is
	// (x + 2y + 4z, 0.5), so a copied vertex shows whether it kept the data of the one it came from.
	const char* const FOLDED_SHEET =
		R"({
	"asset": { "version": "2.0" },
	"scene": 0,
	"scenes": [ { "nodes": [ 0 ] } ],
	"nodes": [ { "mesh": 0 } ],
	"meshes": [ { "primitives": [ {
		"attributes": { "POSITION": 0, "TANGENT": 1, "TEXCOORD_1": 2 }, "indices": 3 } ] } ],
	"buffers": [ { "byteLength": 200, "uri": "data:application/octet-stream;base64,)"
		"AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AACAPwAAgD8AAAAAAACAPwAAAAAAAAAAAACA"
		"PwAAgD8AAAAAAAAAAAAAgD8AAIA/AAAAAAAAAAAAAIA/AACAPwAAAAAAAAAAAACAPwAAgD8AAAAAAAAAAAAAgD8AAAAAAAAAPwAA"
		"gD8AAAA/AAAAQAAAAD8AAIBAAAAAPwAAQEAAAAA/AAABAAIAAQAEAAIAAAADAAEAAAA="
		R"(" } ],
	"bufferViews": [
		{ "buffer": 0, "byteOffset": 0, "byteLength": 60 },
		{ "buffer": 0, "byteOffset": 60, "byteLength": 80 },
		{ "buffer": 0, "byteOffset": 140, "byteLength": 40 },
		{ "buffer": 0, "byteOffset": 180, "byteLength": 18 }
	],
	"accessors": [
		{ "bufferView": 0, "componentType": 5126, "count": 5, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 1 ] },
		{ "bufferView": 1, "componentType": 5126, "count": 5, "type": "VEC4" },
		{ "bufferView": 2, "componentType": 5126, "count": 5, "type": "VEC2" },
		{ "bufferView": 3, "componentType": 5123, "count": 9, "type": "SCALAR" }
	]
})";

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(FOLDED_SHEET, model, report));
	REQUIRE(model.m_Primitives.size() == 1);
	const render::ModelPrimitive& primitive = model.m_Primitives[0];
	const render::MeshGeometry& mesh = primitive.m_Mesh;
	const f32 positionsOfCorners[9][3] =
	{
		{ 0, 0, 0 },
		{ 1, 0, 0 },
		{ 0, 1, 0 },
		{ 1, 0, 0 },
		{ 1, 1, 0 },
		{ 0, 1, 0 },
		{ 0, 0, 0 },
		{ 0, 0, 1 },
		{ 1, 0, 0 },
	};

	const f32 normalsOfFaces[3][3] =
	{
		{ 0, 0, 1 },
		{ 0, 0, 1 },
		{ 0, 1, 0 },
	};

	REQUIRE(mesh.m_Indices.size() == 9);

	for (size_t corner = 0; corner < mesh.m_Indices.size(); ++corner)
	{
		CAPTURE(corner);
		REQUIRE(mesh.m_Indices[corner] < mesh.m_Vertices.size());
		const render::Vertex& vertex = mesh.m_Vertices[mesh.m_Indices[corner]];

		for (u32 axis = 0; axis < 3; ++axis)
		{
			CHECK(vertex.m_Position[axis] == positionsOfCorners[corner][axis]);
			CHECK(std::fabs(vertex.m_Normal[axis] - normalsOfFaces[corner / 3][axis]) < 1e-5f);
		}
	}

	// Five in the file, and one copy of each end of the hard edge. The two faces in one plane still share theirs.
	CHECK(mesh.m_Vertices.size() == 7);
	REQUIRE(primitive.m_SecondUv.size() == mesh.m_Vertices.size() * 2);

	for (size_t v = 0; v < mesh.m_Vertices.size(); ++v)
	{
		const f32* position = mesh.m_Vertices[v].m_Position;
		CHECK(primitive.m_SecondUv[v * 2] == position[0] + 2.0f * position[1] + 4.0f * position[2]);
		CHECK(primitive.m_SecondUv[v * 2 + 1] == 0.5f);
	}

	// They belong to normals the file does not have.
	CHECK(primitive.m_Tangents.empty());
}

TEST_CASE("DegenerateTriangleGetsAUnitNormal")
{
	// Three points on a line: the face has no normal, so the generated vertex normal falls back to +Y instead of (0, 0, 0),
	// which the shader would normalise into NaN.
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIAAAA=",
		"AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAQAAAAAAAAAAAAAABAAIAAAA="
	);

	ReplaceOnce(text, "\"max\": [ 1, 1, 0 ]", "\"max\": [ 2, 0, 0 ]");
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));

	for (const render::Vertex& vertex : model.m_Primitives[0].m_Mesh.m_Vertices)
	{
		const f32 length = std::sqrt
		(
			vertex.m_Normal[0] * vertex.m_Normal[0] + vertex.m_Normal[1] * vertex.m_Normal[1] +
			vertex.m_Normal[2] * vertex.m_Normal[2]
		);

		CHECK(std::fabs(length - 1.0f) < 1e-5f);
		CHECK(vertex.m_Normal[1] == 1.0f);
	}
}

TEST_CASE("ATinyTriangleKeepsItsOwnNormal")
{
	// Legs of 2^-24 units, as in a model in kilometres: the face is small, not flat, and faces +Z like the large one.
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIAAAA=",
		"AAAAAAAAAAAAAAAAAACAMwAAAAAAAAAAAAAAAAAAgDMAAAAAAAABAAIAAAA="
	);

	ReplaceOnce(text, "\"max\": [ 1, 1, 0 ]", "\"max\": [ 5.960464477539063e-08, 5.960464477539063e-08, 0 ]");
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));

	for (const render::Vertex& vertex : model.m_Primitives[0].m_Mesh.m_Vertices)
	{
		CHECK(std::fabs(vertex.m_Normal[2] - 1.0f) < 1e-5f);
	}
}

TEST_CASE("MirroredNodeKeepsItsNegativeScale")
{
	// A node given as a matrix with x mirrored: the decomposed scale keeps the sign (an all-positive scale would describe a
	// different, unmirrored transform).
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"{ \"mesh\": 0, \"translation\": [ 2, 0, 0 ], \"children\": [ 1 ] }",
		"{ \"mesh\": 0, \"matrix\": [ -1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  2, 0, 0, 1 ], \"children\": [ 1 ] }"
	);

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	const render::ModelNode& node = model.m_Nodes[0];
	CHECK(node.m_Scale[0] * node.m_Scale[1] * node.m_Scale[2] < 0.0f);
	CHECK((std::fabs(std::fabs(node.m_Scale[0]) - 1.0f) < 1e-5f && node.m_Translation[0] == 2.0f));
	// Both instances are mirrored: the child inherits the parent's mirror. The draw picks clockwise front faces for them.
	REQUIRE(model.m_Instances.size() == 2);
	CHECK((model.m_Instances[0].m_IsMirrored && model.m_Instances[1].m_IsMirrored));

	// The same mirror given as "scale": [-1, 1, 1] on the child only; mirroring twice (parent and child) cancels out.
	text = TRIANGLE_GLTF;
	ReplaceOnce(text, "\"scale\": [ 2, 2, 2 ]", "\"scale\": [ -1, 1, 1 ]");
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	CHECK((!model.m_Instances[0].m_IsMirrored && model.m_Instances[1].m_IsMirrored));
	ReplaceOnce(text, "\"translation\": [ 2, 0, 0 ],", "\"translation\": [ 2, 0, 0 ], \"scale\": [ 1, 1, -1 ],");

	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	CHECK((model.m_Instances[0].m_IsMirrored && !model.m_Instances[1].m_IsMirrored));

	// DecomposeAffine then composing again gives the mirrored matrix back.
	core::Affine mirrored = core::MakeAffine
	(
		{
			.x = 1,
			.y = 2,
			.z = 3,
		},
		0.5f,
		2.0f
	);

	mirrored.m_Values[1] = -mirrored.m_Values[1]; // mirror y (column 1)
	mirrored.m_Values[5] = -mirrored.m_Values[5];
	mirrored.m_Values[9] = -mirrored.m_Values[9];
	f32 translation[3];
	f32 rotation[4];
	f32 scale[3];
	render::DecomposeAffine(mirrored, translation, rotation, scale);
	// translation * rotation * scale, with the rotation matrix of the unit quaternion (x, y, z, w).
	const f32 x = rotation[0];
	const f32 y = rotation[1];
	const f32 z = rotation[2];
	const f32 w = rotation[3];
	const f32 rotationRows[9] =
	{
		1 - 2 * (y * y + z * z),
		2 * (x * y - z * w),
		2 * (x * z + y * w),
		2 * (x * y + z * w),
		1 - 2 * (x * x + z * z),
		2 * (y * z - x * w),
		2 * (x * z - y * w),
		2 * (y * z + x * w),
		1 - 2 * (x * x + y * y),
	};

	for (u32 row = 0; row < 3; ++row)
	{
		CHECK(std::fabs(translation[row] - mirrored.m_Values[row * 4 + 3]) < 1e-5f);

		for (u32 column = 0; column < 3; ++column)
		{
			const f32 rebuilt = rotationRows[row * 3 + column] * scale[column];
			CHECK(std::fabs(rebuilt - mirrored.m_Values[row * 4 + column]) < 1e-4f);
		}
	}
}

TEST_CASE("AFileWithMoreLightsThanTheShadersTakeSaysSo")
{
	for (const u32 lightCount : { render::MAX_SHADER_LIGHTS, render::MAX_SHADER_LIGHTS + 1 })
	{
		CAPTURE(lightCount);
		std::string roots = "\"scenes\": [ { \"nodes\": [ 0";
		std::string nodes = "\"scale\": [ 2, 2, 2 ] }";

		for (u32 i = 0; i < lightCount; ++i)
		{
			roots += ", " + std::to_string(2 + i); // the triangle file has two nodes
			nodes += ", { \"extensions\": { \"KHR_lights_punctual\": { \"light\": 0 } } }";
		}

		roots += " ] } ], \"extensionsUsed\": [ \"KHR_lights_punctual\" ],"
				 "\"extensions\": { \"KHR_lights_punctual\": { \"lights\": [ { \"type\": \"point\" } ] } },";
		std::string text = TRIANGLE_GLTF;
		ReplaceOnce(text, "\"scenes\": [ { \"nodes\": [ 0 ] } ],", roots.c_str());
		ReplaceOnce(text, "\"scale\": [ 2, 2, 2 ] }", nodes.c_str());
		render::ModelAsset model;
		render::GLTFReport report;
		REQUIRE(ImportGLTFText(text.c_str(), model, report));
		CHECK(model.m_Lights.size() == lightCount);
		CHECK(HasWarningContaining(report, "lights") == (lightCount > render::MAX_SHADER_LIGHTS));
	}
}

TEST_CASE("DispersionAndMaterialVariantsAreNamedAsNotImported")
{
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"\"scenes\": [",
		"\"extensionsUsed\": [ \"KHR_materials_dispersion\", \"KHR_materials_variants\" ],"
		"\"extensions\": { \"KHR_materials_variants\": { \"variants\": [ { \"name\": \"red\" } ] } },"
		"\"scenes\": ["
	);

	ReplaceOnce
	(
		text,
		"\"materials\": [ {",
		"\"materials\": [ { \"extensions\": { \"KHR_materials_dispersion\": { \"dispersion\": 0.1 } },"
	);

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	CHECK(HasWarningContaining(report, "KHR_materials_dispersion"));
	CHECK(HasWarningContaining(report, "KHR_materials_variants"));
}

// An extension a file only uses is no error, but the person must learn that something of it is missing.
TEST_CASE("AnUnknownExtensionAndASecondMaterialModelAreNamedAsNotImported")
{
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"\"scenes\": [",
		"\"extensionsUsed\": [ \"KHR_node_visibility\", \"KHR_texture_transform\", \"KHR_materials_pbrSpecularGlossiness\" ],"
		"\"scenes\": ["
	);

	ReplaceOnce
	(
		text,
		"\"materials\": [ {",
		"\"materials\": [ { \"extensions\": { \"KHR_materials_pbrSpecularGlossiness\": { \"glossinessFactor\": 0.5 } },"
	);

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	CHECK(HasWarningContaining(report, "KHR_node_visibility"));
	CHECK(HasWarningContaining(report, "KHR_materials_pbrSpecularGlossiness"));
	CHECK(!HasWarningContaining(report, "KHR_texture_transform")); // imported
	CHECK(report.m_Warnings.size() == 2);
}

// Without a metallic-roughness block the specification's defaults hold, so nothing is missing; with the older
// specular-glossiness model in its place the look of the file is lost, and the warning names that model.
TEST_CASE("AMaterialWithoutAMetallicRoughnessBlockIsNamedOnlyWhenItUsesAnotherModel")
{
	for (const bool hasOtherModel : { false, true })
	{
		std::string text = TRIANGLE_GLTF;
		ReplaceOnce(text, "\"pbrMetallicRoughness\"", "\"extras\"");

		if (hasOtherModel)
		{
			ReplaceOnce
			(
				text,
				"\"materials\": [ {",
				"\"materials\": [ { \"extensions\": { \"KHR_materials_pbrSpecularGlossiness\": { \"glossinessFactor\": 0.5 } },"
			);
		}

		render::ModelAsset model;
		render::GLTFReport report;
		REQUIRE(ImportGLTFText(text.c_str(), model, report));
		REQUIRE(!model.m_Materials.empty());
		CHECK(model.m_Materials.front().m_Metallic == 1.0f);
		CAPTURE(hasOtherModel);
		CHECK(HasWarningContaining(report, "KHR_materials_pbrSpecularGlossiness") == hasOtherModel);
		CHECK(report.m_Warnings.size() == (hasOtherModel ? 1 : 0));
	}
}

// A texture with a WebP version beside its PNG is shown with the PNG: no picture is missing, so there is nothing to report.
TEST_CASE("AWebPImageBesideAPNGIsNoWarningAndAloneIsOne")
{
	const std::string png = std::string("{ \"uri\": \"data:image/png;base64,") + ONE_PIXEL_PNG_BASE64 + "\" }";
	const std::string images = png + ", { \"uri\": \"data:image/webp;base64,UklGRg==\" }";

	for (const bool hasPNG : { true, false })
	{
		std::string text = TriangleWithImage(images.c_str());
		const std::string texture = std::string("\"textures\": [ { ") + (hasPNG ? "\"source\": 0, " : "") +
			"\"extensions\": { \"EXT_texture_webp\": { \"source\": 1 } } } ]";

		ReplaceOnce(text, "\"textures\": [ { \"source\": 0 } ]", texture.c_str());
		render::ModelAsset model;
		render::GLTFReport report;
		REQUIRE(ImportGLTFText(text.c_str(), model, report));
		CHECK(HasWarningContaining(report, "could not be decoded") == !hasPNG);
	}
}

TEST_CASE("AGLTF1FileIsRefusedAsAnOldVersion")
{
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce(text, "\"version\": \"2.0\"", "\"version\": \"1.0\"");
	render::ModelAsset model;
	render::GLTFReport report;
	CHECK(!ImportGLTFText(text.c_str(), model, report));
	CHECK(report.m_Error.find("glTF 1.0") != std::string::npos);
	CHECK(!ImportGLTFText("{", model, report));
	CHECK(report.m_Error == "not a valid glTF file");
}

// A buffer view without data must not be read through a null pointer.
TEST_CASE("ImageInABufferWithoutDataIsAWarningNotACrash")
{
	std::string text = TriangleWithImage("{ \"bufferView\": 2, \"mimeType\": \"image/png\" }");
	ReplaceOnce(text, "\"buffers\": [ { \"byteLength\": 44,", "\"buffers\": [ { \"byteLength\": 1000 }, { \"byteLength\": 44,");

	ReplaceOnce
	(
		text,
		"{ \"buffer\": 0, \"byteOffset\": 0, \"byteLength\": 36",
		"{ \"buffer\": 1, \"byteOffset\": 0, \"byteLength\": 36"
	);

	ReplaceOnce
	(
		text,
		"{ \"buffer\": 0, \"byteOffset\": 36, \"byteLength\": 6, \"target\": 34963 }",
		"{ \"buffer\": 1, \"byteOffset\": 36, \"byteLength\": 6, \"target\": 34963 }, "
		"{ \"buffer\": 0, \"byteOffset\": 64, \"byteLength\": 100 }"
	);

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	CHECK(model.m_Images[0].m_Rgba.empty());
	CHECK(HasWarningContaining(report, "could not be decoded"));
}

TEST_CASE("SampleModelsFromTheLocalKhronosCloneImport")
{
	const char* root = std::getenv("PRISMLAB_GLTF_SAMPLES");

	if (root == nullptr)
	{
		// Optional data: Tools/Check.py runs this test with the variable set and fails when
		// no model was imported, so a missing folder is reported there. A skip here would mark the whole executable skipped.
		// The line is printed (not only a doctest MESSAGE) so that it is in every log, and it holds the text Check.py looks for.
		std::printf("    PRISMLAB_GLTF_SAMPLES is not set: sample-model import not exercised\n");
		MESSAGE("PRISMLAB_GLTF_SAMPLES is not set: sample-model import not exercised");

		return;
	}

	// Models with their licence as recorded in the sample assets' own README (see Docs/Modules/Render.md
	// "Test assets"): Box, BoxTextured, Avocado, MetalRoughSpheres, FlightHelmet, BoomBox, WaterBottle are CC-BY 4.0 or CC0;
	// DamagedHelmet is excluded because part of its history is CC-BY-NC.
	const char* const MODELS[] =
	{
		"Box/glTF-Binary/Box.glb",
		"BoxTextured/glTF-Binary/BoxTextured.glb",
		"Avocado/glTF-Binary/Avocado.glb",
		"MetalRoughSpheres/glTF-Binary/MetalRoughSpheres.glb",
		"BoomBox/glTF-Binary/BoomBox.glb",
		"WaterBottle/glTF-Binary/WaterBottle.glb",
		"FlightHelmet/glTF/FlightHelmet.gltf",
	};

	u32 importedCount = 0;
	u32 absentCount = 0; // listed models that are not in this clone: skipped, and said so below

	for (const char* relativePath : MODELS)
	{
		const std::string path = std::string(root) + "/" + relativePath;
		render::ModelAsset model;
		render::GLTFReport report;
		const bool ok = render::ImportGLTFFile(path.c_str(), model, report);
		std::printf("    %s: %s", relativePath, ok ? "ok" : report.m_Error.c_str());

		if (ok)
		{
			++importedCount;
			u64 triangles = 0;
			u32 decodedImageCount = 0;

			for (const render::ModelInstance& instance : model.m_Instances)
			{
				triangles += model.m_Primitives[instance.m_Primitive].m_Mesh.m_Indices.size() / 3;
			}

			for (const render::ModelImage& image : model.m_Images)
			{
				decodedImageCount += image.m_Rgba.empty() ? 0u : 1u;
			}

			std::printf
			(
				" (%zu primitives, %zu instances, %llu triangles, %u of %zu images decoded, %zu warnings)",
				model.m_Primitives.size(),
				model.m_Instances.size(),
				static_cast<unsigned long long>(triangles),
				decodedImageCount,
				model.m_Images.size(),
				report.m_Warnings.size()
			);
		}

		std::printf("\n");

		if (std::FILE* probe = std::fopen(path.c_str(), "rb"))
		{
			std::fclose(probe);
			CHECK(ok); // a model that exists must import; one absent from this clone is skipped
			CHECK((!ok || model.m_BoundingSphere.m_Radius > 0.0f));
		}
		else
		{
			++absentCount;
			std::printf("    %s: absent from this clone, skipped\n", relativePath);
		}
	}

	if (absentCount > 0)
	{
		std::printf("    %u of %zu sample models are absent from %s and were skipped\n", absentCount, std::size(MODELS), root);
		MESSAGE(absentCount << " sample model(s) absent from " << root << ", skipped");
	}

	REQUIRE_MESSAGE(importedCount > 0, "no sample model was imported from " << root);
}

TEST_CASE("AGlbContainerIsParsedAndBrokenOnesAreRefused")
{
	// Minimal binary glTF 2.0: 12-byte header, a 4-byte-aligned JSON chunk padded with spaces, and a 4-byte-aligned BIN
	// chunk holding one triangle (three VEC3 float positions followed by three u16 indices and two zero padding bytes).
	constexpr u32 GLB_MAGIC = 0x46546C67u;
	constexpr u32 GLB_VERSION = 2u;
	constexpr u32 GLB_CHUNK_JSON = 0x4E4F534Au;
	constexpr u32 GLB_CHUNK_BIN = 0x004E4942u;
	constexpr u32 GLB_HEADER_BYTES = 12u;
	constexpr u32 GLB_CHUNK_HEADER_BYTES = 8u;
	constexpr u32 GLB_CHUNK_ALIGNMENT = 4u;
	constexpr u32 BIN_PAYLOAD_BYTES = 44u;

	const char* const jsonText = R"({
	"asset": { "version": "2.0" },
	"scene": 0,
	"scenes": [ { "nodes": [ 0 ] } ],
	"nodes": [ { "mesh": 0 } ],
	"meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1 } ] } ],
	"buffers": [ { "byteLength": 44 } ],
	"bufferViews": [
		{ "buffer": 0, "byteOffset": 0, "byteLength": 36, "target": 34962 },
		{ "buffer": 0, "byteOffset": 36, "byteLength": 6, "target": 34963 }
	],
	"accessors": [
		{ "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
		{ "bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR" }
	]
})";

	const auto writeU32 = [](std::vector<u8>& bytes, size_t offset, u32 value)
	{
		bytes[offset + 0] = static_cast<u8>(value & 0xFFu);
		bytes[offset + 1] = static_cast<u8>((value >> 8u) & 0xFFu);
		bytes[offset + 2] = static_cast<u8>((value >> 16u) & 0xFFu);
		bytes[offset + 3] = static_cast<u8>((value >> 24u) & 0xFFu);
	};

	const f32 positions[9] = { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
	const u16 indices[3] = { 0, 1, 2 };
	const size_t rawJsonLength = std::char_traits<char>::length(jsonText);
	const size_t alignmentMask = static_cast<size_t>(GLB_CHUNK_ALIGNMENT - 1u);
	const size_t paddedJsonLength = (rawJsonLength + alignmentMask) & ~alignmentMask;
	const size_t jsonPayloadOffset = GLB_HEADER_BYTES + GLB_CHUNK_HEADER_BYTES;
	const size_t binChunkHeaderOffset = jsonPayloadOffset + paddedJsonLength;
	const size_t binPayloadOffset = binChunkHeaderOffset + GLB_CHUNK_HEADER_BYTES;
	const size_t totalBytes = binPayloadOffset + BIN_PAYLOAD_BYTES;

	std::vector<u8> glb(totalBytes, 0u);
	writeU32(glb, 0u, GLB_MAGIC);
	writeU32(glb, 4u, GLB_VERSION);
	writeU32(glb, 8u, static_cast<u32>(totalBytes));
	writeU32(glb, GLB_HEADER_BYTES, static_cast<u32>(paddedJsonLength));
	writeU32(glb, GLB_HEADER_BYTES + 4u, GLB_CHUNK_JSON);
	std::memcpy(glb.data() + jsonPayloadOffset, jsonText, rawJsonLength);
	std::memset(glb.data() + jsonPayloadOffset + rawJsonLength, ' ', paddedJsonLength - rawJsonLength);
	writeU32(glb, binChunkHeaderOffset, BIN_PAYLOAD_BYTES);
	writeU32(glb, binChunkHeaderOffset + 4u, GLB_CHUNK_BIN);
	std::memcpy(glb.data() + binPayloadOffset, positions, sizeof(positions));
	std::memcpy(glb.data() + binPayloadOffset + sizeof(positions), indices, sizeof(indices));

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(render::ImportGLTFMemory(glb.data(), glb.size(), "", model, report));
	CHECK(report.m_Error.empty());
	REQUIRE(model.m_Primitives.size() == 1);
	REQUIRE(model.m_Instances.size() == 1);
	CHECK(model.m_Primitives[0].m_Mesh.m_Vertices.size() == 3);
	CHECK(model.m_Primitives[0].m_Mesh.m_Indices.size() == 3);

	// Last chunk's declared length past the end of the file: refused with an error.
	std::vector<u8> oversizedChunk = glb;
	writeU32(oversizedChunk, binChunkHeaderOffset, BIN_PAYLOAD_BYTES + 16u);
	render::ModelAsset brokenModel;
	render::GLTFReport brokenReport;
	CHECK_FALSE(render::ImportGLTFMemory(oversizedChunk.data(), oversizedChunk.size(), "", brokenModel, brokenReport));
	CHECK_FALSE(brokenReport.m_Error.empty());

	// Data cut in the middle of the JSON chunk: refused with an error.
	const size_t cutInsideJson = jsonPayloadOffset + paddedJsonLength / 2u;
	CHECK_FALSE(render::ImportGLTFMemory(glb.data(), cutInsideJson, "", brokenModel, brokenReport));
	CHECK_FALSE(brokenReport.m_Error.empty());

	// Data cut in the middle of the BIN chunk: refused with an error.
	const size_t cutInsideBin = binPayloadOffset + BIN_PAYLOAD_BYTES / 2u;
	CHECK_FALSE(render::ImportGLTFMemory(glb.data(), cutInsideBin, "", brokenModel, brokenReport));
	CHECK_FALSE(brokenReport.m_Error.empty());
}

TEST_CASE("ShowcaseNumbersTheImagesItsMaterialsReadAndKeepsTheFactors")
{
	// Two materials read the same image: both point at image number 0 and keep their factors; without a ShowcaseTextures the
	// texture fields stay empty.
	render::ModelAsset model = render::MakeMaterialGridModel(2, 1);
	REQUIRE(model.m_Materials.size() == 2);
	render::ModelImage image;
	image.m_Width = 2;
	image.m_Height = 1;
	image.m_IsSrgb = true;
	image.m_Rgba = { 0, 0, 0, 255, 255, 255, 255, 255 };
	model.m_Images.push_back(image);

	for (render::ModelMaterial& material : model.m_Materials)
	{
		material.m_BaseColor[0] = material.m_BaseColor[1] = material.m_BaseColor[2] = 0.25f;
		material.m_NormalScale = 2.0f;
		material.m_BaseColorTexture.m_Image = 0;
	}

	const render::StressDesc desc = { .m_InstanceCount = 4, .m_MaterialVariantCount = 1 };
	render::StressScene scene;
	render::ShowcaseTextures textures;
	REQUIRE(render::CreateModelShowcase(scene, { &model }, desc, 1.0f, core::HeapAllocator(), &textures));
	CHECK(textures.m_Images.size() == 1);
	CHECK(textures.m_Images[0].m_Model == 0);
	CHECK(textures.m_Images[0].m_Image == 0);
	const render::MaterialRecord& material = scene.m_Materials.m_Pool.m_Items[scene.m_Instances.m_Material[0]];
	CHECK(material.m_BaseColorTexture == 0);
	CHECK(material.m_NormalTexture == render::NO_MATERIAL_TEXTURE);
	CHECK(material.m_EmissiveTexture == render::NO_MATERIAL_TEXTURE);
	// the factor is the glTF factor, not a mean of the texture
	CHECK(material.m_BaseColor[0] == doctest::Approx(0.25f));
	CHECK(material.m_NormalScale == doctest::Approx(2.0f));
	render::DestroyStressScene(scene);

	render::StressScene plain;
	REQUIRE(render::CreateModelShowcase(plain, { &model }, desc, 1.0f));
	CHECK(plain.m_Materials.m_Pool.m_Items[plain.m_Instances.m_Material[0]].m_BaseColorTexture == render::NO_MATERIAL_TEXTURE);
	render::DestroyStressScene(plain);
}

TEST_CASE("ShowcaseVariantZeroKeepsTheModelColoursAndTheFileTangentsReachTheMeshTable")
{
	// Variant 0 of the per-copy tint is the model's own colour, bit for bit; the other variants differ.
	render::ModelAsset model = render::MakeMaterialGridModel(1, 1);
	REQUIRE(model.m_Materials.size() == 1);
	model.m_Materials[0].m_BaseColor[0] = 0.8f;
	model.m_Materials[0].m_BaseColor[1] = 0.4f;
	model.m_Materials[0].m_BaseColor[2] = 0.2f;
	// The primitive's own tangents (xyz and the bitangent sign) are copied into the vertices the scene tables hold.
	constexpr f32 TANGENT_X = 0.25f;
	constexpr f32 TANGENT_Z = 0.5f;
	constexpr f32 TANGENT_SIGN = -1.0f;
	render::ModelPrimitive& primitive = model.m_Primitives[0];
	const size_t vertexCount = primitive.m_Mesh.m_Vertices.size();
	primitive.m_Tangents.assign(vertexCount * render::MODEL_TANGENT_FLOATS, 0.0f);

	for (size_t v = 0; v < vertexCount; ++v)
	{
		primitive.m_Tangents[v * render::MODEL_TANGENT_FLOATS + 0] = TANGENT_X;
		primitive.m_Tangents[v * render::MODEL_TANGENT_FLOATS + 2] = TANGENT_Z;
		primitive.m_Tangents[v * render::MODEL_TANGENT_FLOATS + 3] = TANGENT_SIGN;
	}

	constexpr u32 VARIANTS = 4;
	const render::StressDesc desc = { .m_InstanceCount = 16, .m_MaterialVariantCount = VARIANTS };
	render::StressScene scene;
	REQUIRE(render::CreateModelShowcase(scene, { &model }, desc, 1.0f));
	u32 untintedCount = 0;
	u32 tintedCount = 0;

	for (size_t k = 0; k < scene.m_SourceInstances.size(); ++k)
	{
		const u32 row = scene.m_PlacementFirstRow[k];
		const render::MaterialRecord& record = scene.m_Materials.m_Pool.m_Items[scene.m_Instances.m_Material[row]];
		const bool isVariantZero = scene.m_SourceInstances[k].m_Material % VARIANTS == 0;

		if (isVariantZero)
		{
			++untintedCount;
			CHECK(record.m_BaseColor[0] == model.m_Materials[0].m_BaseColor[0]);
			CHECK(record.m_BaseColor[1] == model.m_Materials[0].m_BaseColor[1]);
			CHECK(record.m_BaseColor[2] == model.m_Materials[0].m_BaseColor[2]);
		}
		else
		{
			++tintedCount;
			CHECK
			(
				(record.m_BaseColor[0] != model.m_Materials[0].m_BaseColor[0] ||
				 record.m_BaseColor[1] != model.m_Materials[0].m_BaseColor[1] ||
				 record.m_BaseColor[2] != model.m_Materials[0].m_BaseColor[2])
			);
		}
	}

	CHECK(untintedCount > 0);
	CHECK(tintedCount > 0);
	REQUIRE(scene.m_Meshes.m_Vertices.size() >= vertexCount);

	for (size_t v = 0; v < vertexCount; ++v)
	{
		CHECK(scene.m_Meshes.m_Vertices[v].m_Tangent[0] == 32);
		CHECK(scene.m_Meshes.m_Vertices[v].m_Tangent[1] == 0.0f);
		CHECK(scene.m_Meshes.m_Vertices[v].m_Tangent[2] == 64);
		CHECK(scene.m_Meshes.m_Vertices[v].m_Tangent[3] == -127);
	}

	render::DestroyStressScene(scene);

	// A primitive without tangents leaves them all zero: the shader derives the frame.
	render::ModelAsset bare = render::MakeMaterialGridModel(1, 1);
	REQUIRE(render::CreateModelShowcase(scene, { &bare }, desc, 1.0f));
	REQUIRE(!scene.m_Meshes.m_Vertices.empty());
	CHECK(scene.m_Meshes.m_Vertices[0].m_Tangent[3] == 0.0f);
	render::DestroyStressScene(scene);
}

TEST_CASE("ShowcaseNamesWhatItsMaterialsLose")
{
	render::ModelAsset model = render::MakeMaterialGridModel(2, 2);
	REQUIRE(model.m_Materials.size() >= 4);
	CHECK(render::FindShowcaseLosses(model).empty());

	model.m_Materials[0].m_AlphaMode = render::AlphaMode::MASK;
	model.m_Materials[1].m_IsDoubleSided = true;
	model.m_Materials[2].m_Name = "Lenses";
	model.m_Materials[2].m_TransmissionFactor = 1.0f;
	model.m_Materials[3].m_ClearcoatFactor = 1.0f;
	const std::vector<std::string> losses = render::FindShowcaseLosses(model);
	REQUIRE(losses.size() == 4);
	CHECK(losses[2].find("Lenses") != std::string::npos);

	render::ModelAsset placed = render::MakeMaterialGridModel(2, 2);
	placed.m_Materials[0].m_NormalTexture.m_Scale[0] = 3.0f; // without an image it places nothing
	REQUIRE(!placed.m_Instances.empty());
	placed.m_Instances[0].m_WorldFromLocal = core::MakeAffine
	(
		{
			.x = 1.0f,
			.y = 0.0f,
			.z = 0.0f,
		},
		0.5f,
		2.0f
	);

	CHECK(render::FindShowcaseLosses(placed).empty());
	placed.m_Materials[0].m_NormalTexture.m_Image = 0;
	CHECK(render::FindShowcaseLosses(placed).size() == 1);
	placed.m_Instances[0].m_WorldFromLocal.m_Values[5] *= 0.2f;
	CHECK(render::FindShowcaseLosses(placed).size() == 2);
}

// The renderer of the showcase culls the back faces of one winding: a mirrored node needs a mesh of the other winding.
TEST_CASE("ShowcaseTurnsTheTrianglesOfMirroredNodesAround")
{
	render::ModelAsset model = render::MakeMaterialGridModel(2, 1);
	REQUIRE(model.m_Instances.size() == 2);
	model.m_Instances[1].m_IsMirrored = true;
	model.m_Instances[1].m_WorldFromLocal.m_Values[0] *= -1.0f;
	render::ModelPrimitive& primitive = model.m_Primitives[model.m_Instances[1].m_Primitive];
	primitive.m_Tangents.assign(primitive.m_Mesh.m_Vertices.size() * render::MODEL_TANGENT_FLOATS, 1.0f);

	render::StressScene scene;
	REQUIRE(render::CreateModelShowcase(scene, { &model }, { .m_InstanceCount = 1, .m_MaterialVariantCount = 1 }, 1.0f));
	REQUIRE(render::InstanceRowCount(scene.m_Instances) == 2);
	const render::MeshRecord& plain = scene.m_Meshes.m_Pool.m_Items[scene.m_Instances.m_Mesh[0]];
	const render::MeshRecord& mirrored = scene.m_Meshes.m_Pool.m_Items[scene.m_Instances.m_Mesh[1]];
	REQUIRE(plain.m_IndexCount == mirrored.m_IndexCount);
	const u32* plainIndices = &scene.m_Meshes.m_Indices[plain.m_FirstIndex];
	const u32* mirroredIndices = &scene.m_Meshes.m_Indices[mirrored.m_FirstIndex];
	CHECK(mirroredIndices[0] == plainIndices[0]);
	CHECK(mirroredIndices[1] == plainIndices[2]);
	CHECK(mirroredIndices[2] == plainIndices[1]);
	CHECK(scene.m_Meshes.m_Vertices[plain.m_BaseVertex].m_Tangent[3] == 127);
	CHECK(scene.m_Meshes.m_Vertices[mirrored.m_BaseVertex].m_Tangent[3] == -127);
	render::DestroyStressScene(scene);
}

TEST_CASE("ShowcaseMakesCopiesOfModelsWithMaterialVariants")
{
	// 6 instances of one sphere mesh, 6 materials
	const render::ModelAsset grid = render::MakeMaterialGridModel(3, 2);

	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(),
		.m_Name = "model showcase" };

	const core::Allocator allocator = core::TrackingAllocator(tracker);
	render::StressScene scene;
	const render::StressDesc desc = { .m_InstanceCount = 50, .m_MaterialVariantCount = 4 };
	REQUIRE(render::CreateModelShowcase(scene, { &grid }, desc, 1.0f, allocator));
	CHECK(core::GetAllocationStats(tracker).m_LiveCount > 0);
	CHECK(scene.m_Meshes.m_Pool.m_Slots.m_Allocator.m_Context == &tracker);
	CHECK(scene.m_Materials.m_Pool.m_Slots.m_Allocator.m_Context == &tracker);
	// every copy brings all instances of the model
	CHECK(render::InstanceRowCount(scene.m_Instances) == 50 * 6);

	CHECK(scene.m_Meshes.m_Pool.m_Slots.m_Count == 1); // one mesh shared by all copies
	std::vector<u32> visible;
	const r::CullView view =
		r::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, r::PassType::FORWARD);

	render::CullInstances(scene.m_Instances, view, visible);
	CHECK(!visible.empty());
	// Tint variants differ: two copies of the same grid cell with different variants have different base colours.
	u32 distinct = 0;
	f32 firstBaseColor[3] = {};

	for (u32 row = 0; row < render::InstanceRowCount(scene.m_Instances); row += 6)
	{
		const render::MaterialRecord& material = scene.m_Materials.m_Pool.m_Items[scene.m_Instances.m_Material[row]];

		if (row == 0)
		{
			std::copy(material.m_BaseColor, material.m_BaseColor + 3, firstBaseColor);
		}

		distinct += (material.m_BaseColor[0] != firstBaseColor[0] ||
			material.m_BaseColor[1] != firstBaseColor[1])
			? 1u
			: 0u;
	}

	CHECK(distinct > 5);
	render::DestroyStressScene(scene);
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0);
	CHECK(!render::CreateModelShowcase(scene, {}, desc, 1.0f, allocator)); // no models: refused
}

TEST_CASE("AnimatedShowcaseKeepsTheNodeScaleBelowEachPlacement")
{
	// ToyCar.glb's root node scales its meshes by 0.0001; `prismlab_render --scene stress --models ToyCar.glb --animate 1` moves
	// placements: a moved placement keeps the model's normalizing and node transforms in instance row `placement` (not its bare
	// transform), and moving it must only shift every row it owns by the same offset.
	std::string text = TRIANGLE_GLTF;
	const std::string nodeScale = "\"scale\": [ 2, 2, 2 ]";
	const std::size_t at = text.find(nodeScale);
	REQUIRE(at != std::string::npos);
	text.replace(at, nodeScale.size(), "\"scale\": [ 0.0001, 0.0001, 0.0001 ]");
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	REQUIRE(model.m_Instances.size() == 2);

	render::StressScene scene;
	const render::StressDesc desc = { .m_InstanceCount = 8, .m_MaterialVariantCount = 1 };
	REQUIRE(render::CreateModelShowcase(scene, { &model }, desc, 1.0f));
	const u32 rowCount = render::InstanceRowCount(scene.m_Instances);
	REQUIRE(rowCount == 8 * 2);
	REQUIRE(scene.m_PlacementFirstRow.size() == 8 + 1);
	const std::vector<core::Affine> before = scene.m_Instances.m_WorldFromLocal;
	std::vector<f32> placementX;

	for (const render::StressInstance& placement : scene.m_SourceInstances)
	{
		placementX.push_back(placement.m_WorldFromLocal.m_Values[3]);
	}

	constexpr u32 FRAME = 3;
	constexpr f32 EVERY_PLACEMENT_PERCENT = 100.0f;
	CHECK(render::AnimateStressScene(scene, FRAME, EVERY_PLACEMENT_PERCENT) == rowCount);
	// the child node's world scale is 0.0001 times the parent's: the two rows of a copy differ by that factor in every run
	constexpr u32 X_AXIS_X = 0;
	constexpr f32 NODE_SCALE = 0.0001f;
	constexpr f32 TOLERANCE = 1e-5f;

	for (u32 placement = 0; placement < 8; ++placement)
	{
		const f32 shift = scene.m_SourceInstances[placement].m_WorldFromLocal.m_Values[3] - placementX[placement];
		CHECK(shift != 0.0f);

		for (u32 row = scene.m_PlacementFirstRow[placement]; row < scene.m_PlacementFirstRow[placement + 1]; ++row)
		{
			const core::Affine& old = before[row];
			const core::Affine& now = scene.m_Instances.m_WorldFromLocal[row];

			for (u32 value = 0; value < 12; ++value)
			{
				// translation x moves with the placement; the rest (rotation, scale, other translation) stays
				const f32 expected = old.m_Values[value] + (value == 3 ? shift : 0.0f);
				CHECK(now.m_Values[value] == doctest::Approx(expected).epsilon(TOLERANCE).scale(1.0f));
			}
		}

		const u32 parent = scene.m_PlacementFirstRow[placement];
		CHECK
		(
			std::fabs(scene.m_Instances.m_WorldFromLocal[parent + 1].m_Values[X_AXIS_X]) ==
			doctest::Approx(std::fabs(scene.m_Instances.m_WorldFromLocal[parent].m_Values[X_AXIS_X]) * NODE_SCALE)
				.epsilon(TOLERANCE)
		);
	}

	render::DestroyStressScene(scene);
}

TEST_CASE("HDRTexelsBeyondHalfFloatAreClamped")
{
	// One RGBE pixel with the largest exponent: 255 * 2^(255 - 136) is about 1.7e38, finite as f32 but far past a half float.
	const char header[] = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 1\n";
	std::vector<u8> file(header, header + sizeof(header) - 1);
	const u8 pixel[] = { 255, 128, 0, 255 }; // R, G, B, shared exponent
	file.insert(file.end(), pixel, pixel + sizeof(pixel));
	u32 width = 0;
	u32 height = 0;
	std::vector<f32> rgb;
	REQUIRE(render::DecodeHDRImage(file.data(), file.size(), width, height, rgb, core::HeapAllocator()));
	REQUIRE((width == 1 && height == 1 && rgb.size() == 3));
	CHECK(rgb[0] == render::MAX_ENVIRONMENT_TEXEL);
	CHECK(rgb[1] == render::MAX_ENVIRONMENT_TEXEL);
	CHECK(rgb[2] == 0.0f);

	AllocationFailure baseline;
	core::AllocationTracker tracker{ .m_Parent = FailingAllocator(baseline) };
	const core::Allocator allocator = core::TrackingAllocator(tracker);
	render::ImageDecodeBuffers pixels;
	REQUIRE(render::DecodeLdrImage(PNG_2X2, sizeof PNG_2X2, width, height, pixels, allocator));
	baseline.m_Attempts = 0;
	REQUIRE(render::DecodeHDRImage(file.data(), file.size(), width, height, pixels, allocator));
	const u64 attemptCount = baseline.m_Attempts;
	CHECK((width == 1 && height == 1));
	CHECK(pixels.m_Rgba.empty());
	CHECK(std::equal(pixels.m_Rgb.begin(), pixels.m_Rgb.end(), rgb.begin(), rgb.end()));
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 1);
	REQUIRE(render::DecodeHDRImage(file.data(), file.size(), width, height, pixels, allocator));
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 1);
	CHECK_FALSE(render::DecodeHDRImage(nullptr, 0, width, height, pixels, allocator));
	CHECK((width == 0 && height == 0));
	CHECK((pixels.m_Rgba.empty() && pixels.m_Rgb.empty()));
	render::DestroyImageDecodeBuffers(allocator, pixels);
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0);
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == core::GetAllocationStats(tracker).m_FreeCount);

	for (u64 failAt = 1; failAt <= attemptCount; ++failAt)
	{
		AllocationFailure failure{ .m_FailAt = failAt };
		core::AllocationTracker failedTracker{ .m_Parent = FailingAllocator(failure) };
		const core::Allocator failing = core::TrackingAllocator(failedTracker);
		const bool isDecoded = render::DecodeHDRImage(file.data(), file.size(), width, height, pixels, failing);
		CHECK(core::GetAllocationStats(failedTracker).m_FailedCount > 0);

		if (!isDecoded)
		{
			CHECK((width == 0 && height == 0));
			CHECK((pixels.m_Rgba.empty() && pixels.m_Rgb.empty()));
		}

		render::DestroyImageDecodeBuffers(failing, pixels);
		CHECK(core::GetAllocationStats(failedTracker).m_LiveCount == 0);
		CHECK(core::GetAllocationStats(failedTracker).m_AllocationCount == core::GetAllocationStats(failedTracker).m_FreeCount);
	}
}

TEST_CASE("OversizedHDRIsRejectedBeforePixelAllocation")
{
	const char header[] = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 16384 +X 16384\n";
	u32 width = 0;
	u32 height = 0;
	REQUIRE(render::ReadImageSize(reinterpret_cast<const u8*>(header), sizeof(header) - 1, width, height));
	CHECK((width == 16384 && height == 16384));
	u32 allocations = 0;
	const core::AllocatorFunctions functions =
	{
		.m_Allocate = [](void* context, u64, u64) -> void*
		{
			++*static_cast<u32*>(context);

			return nullptr;
		},
	};

	std::vector<f32> rgb;
	CHECK_FALSE(render::DecodeHDRImage
	(
		reinterpret_cast<const u8*>(header),
		sizeof(header) - 1,
		width,
		height,
		rgb,
		{ .m_Context = &allocations, .m_Functions = &functions }
	));

	CHECK(allocations == 0);
	u64 largestRequest = 0;
	const core::AllocatorFunctions noPixels =
	{
		.m_Allocate = [](void* context, u64 size, u64) -> void*
		{
			u64& largest = *static_cast<u64*>(context);
			largest = std::max(largest, size);

			return nullptr;
		},
	};

	render::ImageDecodeBuffers pixels;
	CHECK_FALSE(render::DecodeHDRImage
	(
		reinterpret_cast<const u8*>(header),
		sizeof(header) - 1,
		width,
		height,
		pixels,
		{ .m_Context = &largestRequest, .m_Functions = &noPixels }
	));

	// Header parsing may request small format-detection scratch, but never the oversized pixel buffer.
	constexpr u64 OVERSIZED_PIXEL_BYTES = u64{ 16384 } * 16384 * render::DECODED_RGB_CHANNELS * sizeof(f32);
	CHECK(largestRequest < OVERSIZED_PIXEL_BYTES);
	CHECK((width == 0 && height == 0));
	CHECK((pixels.m_Rgba.empty() && pixels.m_Rgb.empty()));
}

// --- Mutated fields ---------------------------------------------------------------------------------------------------
// Single fields of the triangle file set to the values hostile files use (offsets, lengths, strides, counts, component types,
// indices of other objects, sparse accessors, node loops, URI spellings). Whatever the importer answers, it must not crash, and
// an accepted model must point only at things that exist.

namespace
{
	struct FieldMutation
	{
		const char* m_From;
		std::vector<std::string> m_Replacements;
	};

	// A sparse accessor over accessor 0's own buffer views, replacing the type and the start of min.
	std::string SparsePositions(const char* count)
	{
		return std::string(R"("type": "VEC3", "sparse": { "count": )") + count +
			R"(, "indices": { "bufferView": 1, "componentType": 5123 }, "values": { "bufferView": 0 } }, "min")";
	}

	// With `prefix` before the value of a field whose name the mutation keeps: the same value list for several fields.
	std::vector<std::string> WithPrefix(const char* prefix, const std::vector<const char*>& values, const char* suffix)
	{
		std::vector<std::string> replacements;

		for (const char* value : values)
		{
			replacements.push_back(std::string(prefix) + value + suffix);
		}

		return replacements;
	}

	bool PointsOnlyAtWhatExists(const r::ModelAsset& model)
	{
		for (const r::ModelPrimitive& primitive : model.m_Primitives)
		{
			const bool hasMaterial =
				primitive.m_Material == r::NO_MODEL_INDEX || primitive.m_Material < model.m_Materials.size();

			if (!hasMaterial)
			{
				return false;
			}

			for (const u32 index : primitive.m_Mesh.m_Indices)
			{
				if (index >= primitive.m_Mesh.m_Vertices.size())
				{
					return false;
				}
			}
		}

		for (const r::ModelInstance& instance : model.m_Instances)
		{
			const bool hasPrimitive = instance.m_Primitive < model.m_Primitives.size();
			const bool hasMaterial = instance.m_Material == r::NO_MODEL_INDEX || instance.m_Material < model.m_Materials.size();

			if (!hasPrimitive || !hasMaterial)
			{
				return false;
			}
		}

		return true;
	}
} // namespace

TEST_CASE("MutatedFieldsNeverCrashTheImportAndAnAcceptedModelPointsOnlyAtWhatExists")
{
	const std::vector<const char*> counts = { "0", "1", "2", "4", "13", "65535", "4294967295", "-3", "1e30" };
	const std::vector<const char*> sizes =
	{
		"0",
		"1",
		"5",
		"7",
		"35",
		"37",
		"43",
		"45",
		"4294967296",
		"-1",
		"18446744073709551615",
	};

	const std::vector<const char*> strides = { "0", "1", "3", "4", "11", "12", "13", "252", "255", "256", "4096", "-12" };
	const std::vector<const char*> componentTypes = { "5120", "5121", "5122", "5125", "5126", "0", "9999" };
	const std::vector<const char*> objectIndices = { "0", "1", "2", "5", "-1", "4294967295" };
	const std::vector<std::string> sparseCounts =
	{
		SparsePositions("0"),
		SparsePositions("1"),
		SparsePositions("3"),
		SparsePositions("4"),
		SparsePositions("1000"),
	};

	const std::vector<std::string> childLists =
	{
		R"("children": [ 0 ])",
		R"("children": [ 1, 1 ])",
		R"("children": [ 5 ])",
		R"("children": [ -1 ])",
		R"("children": [])",
	};

	const std::vector<std::string> sceneLists =
	{
		R"("scenes": [ { "nodes": [ 1 ] } ])",
		R"("scenes": [ { "nodes": [ 0, 0 ] } ])",
		R"("scenes": [ { "nodes": [ 7 ] } ])",
		R"("scenes": [])",
	};

	const std::vector<std::string> sceneIndices = { R"("scene": 1,)", R"("scene": -1,)", R"("scene": 4294967295,)" };
	const std::vector<std::string> versions =
	{
		R"("version": "1.0")",
		R"("version": "3.0")",
		R"("version": "")",
		R"("version": 2)",
	};

	// The spellings of the buffer's data URI: a missing media type, no base64 marker, upper case, a percent escape in the
	// payload, nothing at all, and paths that leave the model's folder.
	const std::vector<std::string> bufferUris =
	{
		"data:;base64,",
		"data:application/octet-stream,",
		"DATA:application/octet-stream;base64,",
		"data:application/octet-stream;base64,%41AAA",
		"",
		"../x.bin",
		"%2e%2e/x.bin",
		"C:\\x.bin",
	};

	const std::vector<FieldMutation> mutations =
	{
		{ R"("byteOffset": 36)", WithPrefix(R"("byteOffset": )", sizes, "") },
		{ R"("byteLength": 6,)", WithPrefix(R"("byteLength": )", sizes, ",") },
		{ R"("byteLength": 36,)", WithPrefix(R"("byteLength": )", sizes, ",") },
		{ R"("byteLength": 44,)", WithPrefix(R"("byteLength": )", sizes, ",") },
		{ R"("count": 3, "type": "VEC3")", WithPrefix(R"("count": )", counts, R"(, "type": "VEC3")") },
		{ R"("count": 3, "type": "SCALAR")", WithPrefix(R"("count": )", counts, R"(, "type": "SCALAR")") },
		{ R"("componentType": 5126)", WithPrefix(R"("componentType": )", componentTypes, "") },
		{ R"("componentType": 5123)", WithPrefix(R"("componentType": )", componentTypes, "") },
		{
			R"("byteLength": 36, "target": 34962)",
			WithPrefix(R"("byteLength": 36, "byteStride": )", strides, R"(, "target": 34962)"),
		},
		{ R"("bufferView": 0, "componentType")", WithPrefix(R"("bufferView": )", objectIndices, R"(, "componentType")") },
		{ R"("bufferView": 1, "componentType")", WithPrefix(R"("bufferView": )", objectIndices, R"(, "componentType")") },
		{ R"("indices": 1)", WithPrefix(R"("indices": )", objectIndices, "") },
		{ R"("POSITION": 0)", WithPrefix(R"("POSITION": )", objectIndices, "") },
		{ R"("material": 0)", WithPrefix(R"("material": )", objectIndices, "") },
		{
			R"("mesh": 0, "translation": [ 2, 0, 0 ])",
			WithPrefix(R"("mesh": )", objectIndices, R"(, "translation": [ 2, 0, 0 ])"),
		},
		{ R"("type": "VEC3", "min")", sparseCounts },
		{ R"("children": [ 1 ])", childLists },
		{ R"("scenes": [ { "nodes": [ 0 ] } ])", sceneLists },
		{ R"("scene": 0,)", sceneIndices },
		{ R"("version": "2.0")", versions },
		{ "data:application/octet-stream;base64,", bufferUris },
	};

	for (const FieldMutation& mutation : mutations)
	{
		for (const std::string& replacement : mutation.m_Replacements)
		{
			INFO("replaced ", mutation.m_From, " by ", replacement);
			std::string text = TRIANGLE_GLTF;
			ReplaceOnce(text, mutation.m_From, replacement.c_str());
			render::ModelAsset model;
			render::GLTFReport report;
			const bool isImported = ImportGLTFText(text.c_str(), model, report);

			if (isImported)
			{
				CHECK(report.m_Error.empty());
				CHECK(PointsOnlyAtWhatExists(model));
			}
		}
	}
}

TEST_CASE("CombinedAccessorBufferUriAndHierarchyMutationsStayConsistent")
{
	constexpr u32 SPARSE = 1;
	constexpr u32 STRIDE = 2;
	constexpr u32 OFFSET = 4;
	constexpr u32 BUFFER_LENGTH = 8;
	constexpr u32 URI = 16;
	constexpr u32 HIERARCHY = 32;
	constexpr u32 CASE_COUNT = 64;

	for (u32 variant = 0; variant < CASE_COUNT; ++variant)
	{
		INFO("variant ", variant);
		std::string text = TRIANGLE_GLTF;

		if ((variant & SPARSE) != 0)
		{
			ReplaceOnce(text, R"("type": "VEC3", "min")", SparsePositions("1").c_str());
		}

		if ((variant & STRIDE) != 0)
		{
			ReplaceOnce(text, R"("byteLength": 36, "target": 34962)", R"("byteLength": 36, "byteStride": 12, "target": 34962)");
		}

		if ((variant & OFFSET) != 0)
		{
			ReplaceOnce(text, R"("bufferView": 0, "componentType")", R"("bufferView": 0, "byteOffset": 4, "componentType")");
		}

		if ((variant & BUFFER_LENGTH) != 0)
		{
			ReplaceOnce(text, R"("byteLength": 44,)", R"("byteLength": 35,)");
		}

		if ((variant & URI) != 0)
		{
			ReplaceOnce(text, "data:application/octet-stream;base64,", "%2e%2e/missing.bin");
		}

		if ((variant & HIERARCHY) != 0)
		{
			ReplaceOnce(text, R"("children": [ 1 ])", R"("children": [])");
		}

		render::ModelAsset model;
		render::GLTFReport report;
		const bool isImported = ImportGLTFText(text.c_str(), model, report);

		if (isImported)
		{
			CHECK(report.m_Error.empty());
			CHECK(PointsOnlyAtWhatExists(model));
		}
	}
}

TEST_CASE("ExternalBufferInAFolderWithANonASCIINameIsRead")
{
	const std::filesystem::path root =
		platform_test::MakeUniqueTemporaryFolder(reinterpret_cast<const char*>(u8"prismlab_gltf_mod\u00e8le"));

	std::filesystem::create_directories(root);

	// TRIANGLE_GLTF's buffer as a file: three positions, three indices, two bytes of padding.
	const float positions[9] = { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
	const u16 indices[4] = { 0, 1, 2, 0 };
	{
		std::ofstream buffer(root / "tri.bin", std::ios::binary);
		buffer.write(reinterpret_cast<const char*>(positions), sizeof positions);
		buffer.write(reinterpret_cast<const char*>(indices), sizeof indices);
	}

	std::string text = TRIANGLE_GLTF;
	const size_t start = text.find("data:application/octet-stream");
	REQUIRE(start != std::string::npos);
	text.replace(start, text.find('"', start) - start, "tri.bin");
	std::ofstream(root / "tri.gltf", std::ios::binary) << text;

	const std::u8string path = (root / "tri.gltf").u8string();
	render::ModelAsset model;
	render::GLTFReport report;
	CHECK_MESSAGE(render::ImportGLTFFile(reinterpret_cast<const char*>(path.c_str()), model, report), report.m_Error);
	CHECK(model.m_Primitives.size() == 1);
	std::filesystem::remove_all(root);
}

TEST_CASE("AnEmptyExternalBufferFileIsRefusedByName")
{
	const std::filesystem::path root = platform_test::MakeUniqueTemporaryFolder("prismlab_gltf_empty_buffer");
	std::filesystem::create_directories(root);
	std::ofstream(root / "tri.bin", std::ios::binary).flush();

	std::string text = TRIANGLE_GLTF;
	const size_t start = text.find("data:application/octet-stream");
	REQUIRE(start != std::string::npos);
	text.replace(start, text.find('"', start) - start, "tri.bin");

	// The file says 44 bytes, then nothing: a length of 0 and none at all, where the file's own size is read.
	for (const char* length : { R"("byteLength": 44,)", R"("byteLength": 0,)", "" })
	{
		CAPTURE(length);
		std::string variant = text;
		ReplaceOnce(variant, R"("byteLength": 44,)", length);
		std::ofstream(root / "tri.gltf", std::ios::binary) << variant;

		render::ModelAsset model;
		render::GLTFReport report;
		CHECK_FALSE(render::ImportGLTFFile((root / "tri.gltf").string().c_str(), model, report));
		CHECK_MESSAGE(report.m_Error.find("buffer") != std::string::npos, report.m_Error);
	}

	std::filesystem::remove_all(root);
}

TEST_CASE("JSONEscapesInNamesAndURIsAreDecoded")
{
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce(text, "red metal", "M\\u00fcnze \\/ 1");
	ReplaceOnce(text, "application/octet-stream", "application\\/octet-stream");
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	REQUIRE(model.m_Materials.size() == 1);
	CHECK(model.m_Materials[0].m_Name == "M\xc3\xbcnze / 1");
}

// JSON writes a character beyond U+FFFF as two escapes, the halves of a pair.
TEST_CASE("ACharacterOfTwoJSONEscapesIsReadAsOne")
{
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce(text, "red metal", "\\ud83d\\ude00 \\ud83d \\ude00");
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	REQUIRE(model.m_Materials.size() == 1);
	// a half on its own is no character: the replacement character stands for it
	CHECK(model.m_Materials[0].m_Name == "\xf0\x9f\x98\x80 \xef\xbf\xbd \xef\xbf\xbd");
}

TEST_CASE("ABufferFileNamedWithTwoJSONEscapesIsRead")
{
	const std::filesystem::path root = platform_test::MakeUniqueTemporaryFolder("prismlab_gltf_escaped_pair");
	std::filesystem::create_directories(root);

	// TRIANGLE_GLTF's buffer as a file: three positions, three indices, two bytes of padding.
	const float positions[9] = { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
	const u16 indices[4] = { 0, 1, 2, 0 };
	{
		std::ofstream buffer(root / u8"\U00020000.bin", std::ios::binary);
		buffer.write(reinterpret_cast<const char*>(positions), sizeof positions);
		buffer.write(reinterpret_cast<const char*>(indices), sizeof indices);
	}

	std::string text = TRIANGLE_GLTF;
	const size_t start = text.find("data:application/octet-stream");
	REQUIRE(start != std::string::npos);
	text.replace(start, text.find('"', start) - start, "\\ud840\\udc00.bin");
	std::ofstream(root / "tri.gltf", std::ios::binary) << text;

	render::ModelAsset model;
	render::GLTFReport report;
	CHECK_MESSAGE(render::ImportGLTFFile((root / "tri.gltf").string().c_str(), model, report), report.m_Error);
	CHECK(model.m_Primitives.size() == 1);
	std::filesystem::remove_all(root);
}

TEST_CASE("IgnoredVertexColoursAreReported")
{
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce(text, "\"POSITION\": 0 }", "\"POSITION\": 0, \"COLOR_0\": 0 }");
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	CHECK(HasWarningContaining(report, "vertex colours"));
}

// Exporters write the names of all shape keys, also when they leave some or all of the keys out.
TEST_CASE("NamesOfMorphTargetsThatAreMissingDoNotRefuseTheFile")
{
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce(text, "\"meshes\": [ {", "\"meshes\": [ { \"extras\": { \"targetNames\": [ \"smile\", \"frown\" ] },");
	render::ModelAsset model;
	render::GLTFReport report;
	CHECK(ImportGLTFText(text.c_str(), model, report));
	CHECK(report.m_Error.empty());
	CHECK(model.m_Primitives.size() == 1);
}

TEST_CASE("ScenesThatAreNotShownAreReported")
{
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce
	(
		text,
		"\"scenes\": [ { \"nodes\": [ 0 ] } ]",
		"\"scenes\": [ { \"nodes\": [ 0 ] }, { \"name\": \"other\", \"nodes\": [ 2 ] } ]"
	);

	ReplaceOnce(text, "\"scale\": [ 2, 2, 2 ] }", "\"scale\": [ 2, 2, 2 ] }, { \"name\": \"root of the other scene\" }");

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportGLTFText(text.c_str(), model, report));
	CHECK(HasWarningContaining(report, "scene"));
}

TEST_CASE("ASceneWithoutMeshesInAFileThatHasMeshesIsNamedAsTheReason")
{
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce(text, "\"scene\": 0", "\"scene\": 1");
	ReplaceOnce(text, "\"scenes\": [ { \"nodes\": [ 0 ] } ]", "\"scenes\": [ { \"nodes\": [ 0 ] }, { \"nodes\": [ 2 ] } ]");
	ReplaceOnce(text, "\"scale\": [ 2, 2, 2 ] }", "\"scale\": [ 2, 2, 2 ] }, { \"name\": \"empty\" }");
	render::ModelAsset model;
	render::GLTFReport report;
	CHECK_FALSE(ImportGLTFText(text.c_str(), model, report));
	CHECK(report.m_Error.find("scene") != std::string::npos);
}

// One scene that leaves the nodes with the meshes out: the file has a mesh, it is only not shown.
TEST_CASE("AMeshOutsideTheOnlySceneIsNamedAsTheReason")
{
	std::string text = TRIANGLE_GLTF;
	ReplaceOnce(text, "\"scenes\": [ { \"nodes\": [ 0 ] } ]", "\"scenes\": [ { \"nodes\": [ 2 ] } ]");
	ReplaceOnce(text, "\"scale\": [ 2, 2, 2 ] }", "\"scale\": [ 2, 2, 2 ] }, { \"name\": \"empty\" }");
	render::ModelAsset model;
	render::GLTFReport report;
	CHECK_FALSE(ImportGLTFText(text.c_str(), model, report));
	CHECK(report.m_Error.find("scene") != std::string::npos);
}
