// Source/Fuzz/Tests/DamagedInputTests.cpp
// The programs of Source/Fuzz in an ordinary test run. For each loader the good seed must load and give what it holds;
// then the loader's fuzz function gets that seed, cut short at fixed places and with one bit changed at fixed places.
// A crash or a failed FUZZ_REQUIRE ends the test program.

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "doctest/doctest.h"

#include "Fuzz/UndoFileSeed.h"

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"
#include "Editor/DocumentFile.h"
#include "Editor/NodeClipboard.h"
#include "Editor/Settings.h"
#include "Editor/Tour.h"
#include "Material/MaterialX.h"
#include "Render/GLTFImport.h"
#include "Render/ImageDecode.h"
#include "Render/TextureCache.h"
#include "Scene/Scene.h"
#include "Scene/SceneJSON.h"
#include "Undo/UndoHistory.h"

extern "C"
{
	int TestClipboardInput(const u8* data, std::size_t size);
	int TestDocumentInput(const u8* data, std::size_t size);
	int TestGLTFInput(const u8* data, std::size_t size);
	int TestImageInput(const u8* data, std::size_t size);
	int TestMaterialXInput(const u8* data, std::size_t size);
	int TestSceneInput(const u8* data, std::size_t size);
	int TestSettingsInput(const u8* data, std::size_t size);
	int TestTextureCacheInput(const u8* data, std::size_t size);
	int TestTourInput(const u8* data, std::size_t size);
	int TestUndoFileInput(const u8* data, std::size_t size);
	std::size_t TestTextureCacheMutator(u8* data, std::size_t size, std::size_t maxSize, u32 seed);
	std::size_t TestUndoFileMutator(u8* data, std::size_t size, std::size_t maxSize, u32 seed);

	// stands in for libFuzzer: the mutators then only repair the hash of bytes this test has changed
	std::size_t LLVMFuzzerMutate(u8*, std::size_t size, std::size_t)
	{
		return size;
	}
}

namespace
{
	using LoadFunction = int (*)(const u8* data, std::size_t size);
	using RepairFunction = std::size_t (*)(u8* data, std::size_t size, std::size_t maxSize, u32 seed);

	constexpr std::size_t CUT_COUNT = 16;
	constexpr std::size_t CHANGE_COUNT = 48;
	constexpr std::size_t SEED_CAPACITY = 64 * 1024;
	// where the KTX2 header holds the offset of level 0
	constexpr std::size_t FIRST_LEVEL_OFFSET_ENTRY = 80;
	// a mutator seed that does not start over from its own seed file
	constexpr u32 KEEP_INPUT = 1;

	// One input of a loader and how it was made from the good seed, for the report of a failure.
	struct DamagedInput
	{
		std::vector<u8> m_Bytes;
		std::string m_Change;
	};

	std::vector<DamagedInput> MakeDamagedInputs(const std::vector<u8>& seed)
	{
		std::vector<DamagedInput> inputs;
		inputs.push_back
		(
			{
				.m_Bytes = seed,
				.m_Change = "unchanged",
			}
		);

		inputs.push_back
		(
			{
				.m_Bytes = {},
				.m_Change = "empty",
			}
		);

		for (std::size_t cut = 1; cut < CUT_COUNT; ++cut)
		{
			const std::size_t length = seed.size() * cut / CUT_COUNT;
			inputs.push_back
			(
				{
					.m_Bytes = std::vector<u8>(seed.begin(), seed.begin() + static_cast<std::ptrdiff_t>(length)),
					.m_Change = "cut to " + std::to_string(length) + " bytes",
				}
			);
		}

		for (std::size_t change = 0; change < CHANGE_COUNT; ++change)
		{
			const std::size_t position = seed.size() * change / CHANGE_COUNT;
			const std::size_t bit = change % 8;
			std::vector<u8> changed = seed;
			changed[position] ^= static_cast<u8>(1u << bit);
			inputs.push_back
			(
				{
					.m_Bytes = changed,
					.m_Change = "bit " + std::to_string(bit) + " of byte " + std::to_string(position) + " changed",
				}
			);
		}

		return inputs;
	}

	// doctest prints the INFO line only for a failure, also when the loader ends the process (FUZZ_REQUIRE, a crash).
	void Feed(const char* loader, const char* seedName, LoadFunction load, const std::vector<u8>& seed, RepairFunction repair)
	{
		std::vector<DamagedInput> inputs = MakeDamagedInputs(seed);

		for (DamagedInput& input : inputs)
		{
			INFO("loader ", loader, ", seed ", seedName, " of ", seed.size(), " bytes, ", input.m_Change);
			std::vector<u8>& bytes = input.m_Bytes;

			if (repair != nullptr && bytes.size() == seed.size())
			{
				repair(bytes.data(), bytes.size(), bytes.size(), KEEP_INPUT);
			}

			CHECK(load(bytes.data(), bytes.size()) == 0);
		}
	}

	std::vector<u8> ToBytes(std::string_view text)
	{
		return std::vector<u8>(text.begin(), text.end());
	}

	// The mutator writes its own seed file when it is given nothing.
	std::vector<u8> SealedSeed(RepairFunction repair)
	{
		std::vector<u8> seed(SEED_CAPACITY);
		seed.resize(repair(seed.data(), 0, seed.size(), 0));
		REQUIRE(!seed.empty());

		return seed;
	}

	std::unique_ptr<editor::MaterialDocument> EmptyDocument()
	{
		std::string error;
		const editor::DocumentFile emptyFile;
		std::unique_ptr<editor::MaterialDocument> document = editor::BuildDocumentFromFile(emptyFile, "seed", &error);
		REQUIRE_MESSAGE(document != nullptr, error);

		return document;
	}
} // namespace

TEST_CASE("Damaged documents")
{
	const std::string_view seed =
		R"({"m_Version":2,"m_Type":"material",)"
		R"("m_Nodes":[{"m_Type":"OpenPbrSurface","m_Position":[0,0]},{"m_Type":"MaterialOutput","m_Position":[300,0]}],)"
		R"("m_Links":[{"m_FromNode":0,"m_FromOutput":0,"m_ToNode":1,"m_ToInput":0}]})";
	editor::DocumentFile file;
	std::string error;
	REQUIRE_MESSAGE(editor::ReadDocumentText(fuzz::EditorRegistry(), seed, file, &error), error);
	REQUIRE_MESSAGE(editor::ValidateDocumentFile(file, &error), error);
	u32 skippedLinkCount = 0;
	const std::unique_ptr<editor::MaterialDocument> document =
		editor::BuildDocumentFromFile(file, "seed", &error, &skippedLinkCount);

	REQUIRE_MESSAGE(document != nullptr, error);
	CHECK(skippedLinkCount == 0);
	CHECK(document->View().m_Nodes.size() == 2);
	CHECK(document->View().m_Links.size() == 1);
	Feed("document", "two nodes", &TestDocumentInput, ToBytes(seed), nullptr);
}

TEST_CASE("Damaged clipboard text")
{
	const std::unique_ptr<editor::MaterialDocument> document = EmptyDocument();
	const std::string type = editor::ClipboardType(*document);
	const std::string seed = R"({"m_Version":2,"m_Type":")" + type +
		R"(","m_Nodes":[{"m_Type":"RGB","m_Position":[0,0]},{"m_Type":"OpenPbrSurface","m_Position":[300,0]}],)"
		R"("m_Links":[{"m_FromNode":0,"m_FromOutput":0,"m_ToNode":1,"m_ToInput":0}]})";
	editor::DocumentFile copied;
	std::string error;
	REQUIRE_MESSAGE(editor::ReadClipboardText(fuzz::EditorRegistry(), seed, type, copied, &error), error);
	std::vector<std::string> skippedTypes;
	const editor::NodeInsertion insertion =
		editor::PlanNodeInsertion(copied, document->NodeTypes(), document->CanAddReroute(), skippedTypes);

	CHECK(skippedTypes.empty());
	CHECK(insertion.m_Nodes.size() == 2);
	CHECK(insertion.m_Links.size() == 1);
	Feed("clipboard", "two nodes", &TestClipboardInput, ToBytes(seed), nullptr);
}

TEST_CASE("Damaged settings")
{
	const std::string_view seed = R"({"m_Version":1,"m_Settings":{"m_ShowGrid":false}})";
	editor::UserSettings settings;
	std::string error;
	REQUIRE_MESSAGE(editor::ReadSettingsText(fuzz::EditorRegistry(), seed, settings, &error), error);
	CHECK(!settings.m_ShowGrid);
	Feed("settings", "grid off", &TestSettingsInput, ToBytes(seed), nullptr);
}

TEST_CASE("Damaged scene")
{
	const std::string_view seed =
		R"({"m_FileVersion":1,"m_Names":["a","b"],"m_Parents":[4294967295,0],"m_Locals":[{},{}],"m_IsVisible":[1,1],)"
		R"("m_ModelInstances":[4294967295,4294967295],"m_SourceNodes":[4294967295,4294967295]})";
	scene::SceneTables loaded;
	const scene::SceneCheck result = scene::SceneFromJSON(loaded, seed, fuzz::EditorRegistry());
	REQUIRE_MESSAGE(result.m_IsValid, result.m_Message);
	CHECK(scene::NodeCount(loaded) == 2);
	Feed("scene", "two nodes", &TestSceneInput, ToBytes(seed), nullptr);
}

TEST_CASE("Damaged tour")
{
	const std::string_view seed = R"({"m_Version":2,"m_Steps":[{"m_Command":"ADD_NODE","m_NodeType":"Value"}]})";
	editor::TourFile file;
	std::string error;
	REQUIRE_MESSAGE(editor::ReadTourText(fuzz::EditorRegistry(), seed, file, &error), error);
	CHECK(file.m_Steps.size() == 1);
	const std::unique_ptr<editor::MaterialDocument> document = EmptyDocument();
	editor::TourRun run;
	REQUIRE(editor::StartTour(run, file, false) == editor::TourStatus::READY);
	editor::BeginTour(run, *document);
	REQUIRE_MESSAGE(editor::TourNext(run, *document), run.m_Error);
	document->Update();
	CHECK(document->View().m_Nodes.size() == 1);
	Feed("tour", "one step", &TestTourInput, ToBytes(seed), nullptr);
}

TEST_CASE("Damaged MaterialX")
{
	std::ifstream stream(PRISMLAB_DAMAGED_INPUT_MTLX, std::ios::binary);
	const std::string seed((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
	REQUIRE(!seed.empty());
	material::MaterialDescription description;
	material::Report report;
	REQUIRE(material::ImportMaterialX(seed, fuzz::Catalog(), {}, description, report));
	// the sample material the golden file was written from has this many nodes
	CHECK(description.m_Nodes.size() == 8);
	Feed("MaterialX", "Copper.mtlx", &TestMaterialXInput, ToBytes(seed), nullptr);
}

TEST_CASE("Damaged model")
{
	const std::string_view seed =
		R"gltf({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],"meshes)gltf"
		R"gltf(":[{"primitives":[{"attributes":{"POSITION":0},"indices":1}]}],"accessors":[{"bufferView":)gltf"
		R"gltf(0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},{"bufferView":)gltf"
		R"gltf(1,"componentType":5123,"count":3,"type":"SCALAR"}],"bufferViews":[{"buffer":0,"byteLength")gltf"
		R"gltf(:36},{"buffer":0,"byteOffset":36,"byteLength":6}],"buffers":[{"byteLength":42,"uri":"data:)gltf"
		R"gltf(application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIA"})gltf"
		R"gltf(]})gltf";
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(render::ImportGLTFMemory(reinterpret_cast<const u8*>(seed.data()), seed.size(), "", model, report));
	REQUIRE(model.m_Primitives.size() == 1);
	CHECK(model.m_Primitives[0].m_Mesh.m_Indices.size() == 3);
	Feed("glTF", "one triangle", &TestGLTFInput, ToBytes(seed), nullptr);
}

TEST_CASE("Damaged images")
{
	const std::vector<u8> png =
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
		0x1a,
		0x49,
		0x44,
		0x41,
		0x54,
		0x78,
		0x9c,
		0x63,
		0x60,
		0x60,
		0xe7,
		0x13,
		0x95,
		0x51,
		0xd6,
		0x32,
		0x64,
		0xe0,
		0x15,
		0x91,
		0x56,
		0xd2,
		0x34,
		0x30,
		0xb7,
		0x03,
		0x00,
		0x0d,
		0x62,
		0x01,
		0xf1,
		0xa8,
		0x7a,
		0x78,
		0x13,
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

	const std::vector<u8> exr =
	{
		0x76,
		0x2f,
		0x31,
		0x01,
		0x02,
		0x00,
		0x00,
		0x00,
		0x63,
		0x68,
		0x61,
		0x6e,
		0x6e,
		0x65,
		0x6c,
		0x73,
		0x00,
		0x63,
		0x68,
		0x6c,
		0x69,
		0x73,
		0x74,
		0x00,
		0x37,
		0x00,
		0x00,
		0x00,
		0x42,
		0x00,
		0x01,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x01,
		0x00,
		0x00,
		0x00,
		0x01,
		0x00,
		0x00,
		0x00,
		0x47,
		0x00,
		0x01,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x01,
		0x00,
		0x00,
		0x00,
		0x01,
		0x00,
		0x00,
		0x00,
		0x52,
		0x00,
		0x01,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x01,
		0x00,
		0x00,
		0x00,
		0x01,
		0x00,
		0x00,
		0x00,
		0x00,
		0x63,
		0x6f,
		0x6d,
		0x70,
		0x72,
		0x65,
		0x73,
		0x73,
		0x69,
		0x6f,
		0x6e,
		0x00,
		0x63,
		0x6f,
		0x6d,
		0x70,
		0x72,
		0x65,
		0x73,
		0x73,
		0x69,
		0x6f,
		0x6e,
		0x00,
		0x01,
		0x00,
		0x00,
		0x00,
		0x00,
		0x64,
		0x61,
		0x74,
		0x61,
		0x57,
		0x69,
		0x6e,
		0x64,
		0x6f,
		0x77,
		0x00,
		0x62,
		0x6f,
		0x78,
		0x32,
		0x69,
		0x00,
		0x10,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x03,
		0x00,
		0x00,
		0x00,
		0x03,
		0x00,
		0x00,
		0x00,
		0x64,
		0x69,
		0x73,
		0x70,
		0x6c,
		0x61,
		0x79,
		0x57,
		0x69,
		0x6e,
		0x64,
		0x6f,
		0x77,
		0x00,
		0x62,
		0x6f,
		0x78,
		0x32,
		0x69,
		0x00,
		0x10,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x03,
		0x00,
		0x00,
		0x00,
		0x03,
		0x00,
		0x00,
		0x00,
		0x6c,
		0x69,
		0x6e,
		0x65,
		0x4f,
		0x72,
		0x64,
		0x65,
		0x72,
		0x00,
		0x6c,
		0x69,
		0x6e,
		0x65,
		0x4f,
		0x72,
		0x64,
		0x65,
		0x72,
		0x00,
		0x01,
		0x00,
		0x00,
		0x00,
		0x00,
		0x70,
		0x69,
		0x78,
		0x65,
		0x6c,
		0x41,
		0x73,
		0x70,
		0x65,
		0x63,
		0x74,
		0x52,
		0x61,
		0x74,
		0x69,
		0x6f,
		0x00,
		0x66,
		0x6c,
		0x6f,
		0x61,
		0x74,
		0x00,
		0x04,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x80,
		0x3f,
		0x73,
		0x63,
		0x72,
		0x65,
		0x65,
		0x6e,
		0x57,
		0x69,
		0x6e,
		0x64,
		0x6f,
		0x77,
		0x43,
		0x65,
		0x6e,
		0x74,
		0x65,
		0x72,
		0x00,
		0x76,
		0x32,
		0x66,
		0x00,
		0x08,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x73,
		0x63,
		0x72,
		0x65,
		0x65,
		0x6e,
		0x57,
		0x69,
		0x6e,
		0x64,
		0x6f,
		0x77,
		0x57,
		0x69,
		0x64,
		0x74,
		0x68,
		0x00,
		0x66,
		0x6c,
		0x6f,
		0x61,
		0x74,
		0x00,
		0x04,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x80,
		0x3f,
		0x00,
		0x59,
		0x01,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x79,
		0x01,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x99,
		0x01,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0xb9,
		0x01,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x00,
		0x18,
		0x00,
		0x00,
		0x00,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x01,
		0x00,
		0x00,
		0x00,
		0x18,
		0x00,
		0x00,
		0x00,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x02,
		0x00,
		0x00,
		0x00,
		0x18,
		0x00,
		0x00,
		0x00,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x03,
		0x00,
		0x00,
		0x00,
		0x18,
		0x00,
		0x00,
		0x00,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
		0x00,
		0x3c,
	};

	const std::vector<u8> hdr = ToBytes("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 1\n@@@\x81");
	u32 width = 0;
	u32 height = 0;
	std::vector<u8> rgba;
	std::vector<f32> rgb;
	REQUIRE(render::DecodeLdrImage(png.data(), png.size(), width, height, rgba, core::HeapAllocator()));
	CHECK(width == 2);
	CHECK(height == 2);
	REQUIRE(render::DecodeHDRImage(hdr.data(), hdr.size(), width, height, rgb, core::HeapAllocator()));
	CHECK(width == 1);
	CHECK(height == 1);
	REQUIRE(render::DecodeEXRImage(exr.data(), exr.size(), width, height, rgb));
	CHECK(width == 4);
	CHECK(height == 4);
	Feed("image", "PNG", &TestImageInput, png, nullptr);
	Feed("image", "HDR", &TestImageInput, hdr, nullptr);
	Feed("image", "EXR", &TestImageInput, exr, nullptr);
}

TEST_CASE("Damaged texture cache file")
{
	std::vector<u8> seed = SealedSeed(&TestTextureCacheMutator);
	render::CompressedTexture texture;
	u64 key = 0;
	REQUIRE(render::ParseCompressedTexture(seed.data(), seed.size(), texture, key));
	CHECK(texture.m_Width == 16);
	CHECK(texture.m_Levels.size() == 5);

	// a changed pixel block is refused until the mutator has written the hash that fits it
	u64 levelOffset = 0;
	std::memcpy(&levelOffset, seed.data() + FIRST_LEVEL_OFFSET_ENTRY, sizeof levelOffset);
	REQUIRE(levelOffset < seed.size());
	std::vector<u8> changed = seed;
	changed[levelOffset] ^= 1u;
	CHECK(!render::ParseCompressedTexture(changed.data(), changed.size(), texture, key));
	CHECK(TestTextureCacheMutator(changed.data(), changed.size(), changed.size(), KEEP_INPUT) == changed.size());
	CHECK(render::ParseCompressedTexture(changed.data(), changed.size(), texture, key));
	CHECK(changed != seed);
	Feed("texture cache", "BC7", &TestTextureCacheInput, seed, &TestTextureCacheMutator);
}

TEST_CASE("Damaged undo file")
{
	const std::vector<u8> seed = SealedSeed(&TestUndoFileMutator);
	const std::unique_ptr<editor::MaterialDocument> document = fuzz::BuildBase();
	undo::UndoHistory& history = document->RestorableHistory();
	const std::span<const u8> bytes = { seed.data(), seed.size() };
	REQUIRE(undo::ReadHistory(bytes, fuzz::Context(), history) == undo::UndoFileStatus::OK);
	CHECK(history.m_Steps.size() > 1);
	Feed("undo file", "edit history", &TestUndoFileInput, seed, &TestUndoFileMutator);
}
