// Source/Render/Tests/MaterialCompileTests.cpp
// Host-free tests of the material compile step (MaterialCompile.h). They need no DXC and no GPU: the "compiled" blobs are put
// into the shader service's disk cache by hand, so a submit of a cached text is ready at once and any other text fails at once
// (the DXC path cannot start, and without a job system a compile runs on the submitting thread).

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Compression/Compress.h"
#include "Core/Arena.h"
#include "Core/TrackingAllocator.h"
#include "Render/Device.h"
#include "Render/MaterialCompile.h"
#include "Render/MaterialPreview.h"
#include "Render/MaterialProgram.h"

namespace fs = std::filesystem;

namespace
{
	constexpr render::MaterialCompilePart PARTS[2] =
	{
		{ .m_EntryPoint = "VSTest", .m_Profile = "vs_6_0" },
		{ .m_EntryPoint = "PSTest", .m_Profile = "ps_6_0" },
	};
	constexpr u64 MATERIAL_NUMBER = 7;
	constexpr f32 FIRST_VALUE = 0.25f;
	constexpr f32 SECOND_VALUE = 0.75f;

	// A shader service over a temporary cache folder, removed with the fixture.
	struct CachedShaders
	{
		fs::path m_Folder;
		material::ShaderService* m_Service = nullptr;

		CachedShaders()
		{
			std::random_device entropy;
			m_Folder = fs::temp_directory_path() / ("prismlab_material_compile_tests_" + std::to_string(entropy()));

			const material::ShaderServiceDesc desc =
			{
				.m_CacheDirectory = m_Folder.string(),
				.m_DXCPath = "prismlab_no_such_dxc",
				.m_UseInProcessCompiler = false,
			};

			m_Service = material::ShaderServiceCreate(desc, nullptr);
		}

		~CachedShaders()
		{
			material::ShaderServiceDestroy(m_Service);
			std::error_code error;
			fs::remove_all(m_Folder, error);
		}

		CachedShaders(const CachedShaders&) = delete;
		CachedShaders& operator=(const CachedShaders&) = delete;

		// Puts a blob for one part of `hlsl` where the service looks for it: a file named after the request's hash.
		bool Add(const std::string& hlsl, u32 part)
		{
			const material::ShaderRequest request =
			{
				.m_Hlsl = hlsl,
				.m_Target = material::ShaderTarget::SPIRV,
				.m_EntryPoint = PARTS[part].m_EntryPoint,
				.m_Profile = PARTS[part].m_Profile,
			};

			char fileName[32] = {};
			std::snprintf
			(
				fileName,
				sizeof fileName,
				"%016llx.spv",
				static_cast<unsigned long long>(material::ShaderHash(*m_Service, request))
			);

			const std::vector<u8> blob = { 1, 2, 3, static_cast<u8>(part) };
			std::vector<u8> packed;

			if (compress::Compress(blob.data(), blob.size(), {}, packed) != compress::Status::OK)
			{
				return false;
			}

			std::ofstream file(m_Folder / fileName, std::ios::binary);
			file.write(reinterpret_cast<const char*>(packed.data()), static_cast<std::streamsize>(packed.size()));

			return file.good();
		}
	};

	// Submits both parts of `hlsl` with one parameter slot that holds `value`.
	void Submit(render::MaterialCompile& compile, CachedShaders& shaders, const std::string& hlsl, f32 value)
	{
		const material::ParameterPlace place{};
		render::SubmitMaterialCompile
		(
			compile,
			*shaders.m_Service,
			material::ShaderRequester::MATERIAL_PROGRAM,
			MATERIAL_NUMBER,
			material::ShaderTarget::SPIRV,
			hlsl,
			PARTS,
			{ material::Vec4{ .x = value } },
			{ &place, 1 }
		);
	}

	// Polls, and builds (successfully or not) when the poll offers new shaders; true when it did.
	bool PollAndBuild(render::MaterialCompile& compile, bool isBuilt)
	{
		if (!render::PollMaterialCompile(compile))
		{
			return false;
		}

		material::ShaderResult results[2];
		REQUIRE(render::CopyMaterialCompileResults(compile, results));
		CHECK((results[0].m_Blob.size() == 4 && results[0].m_Blob[3] == 0 && results[1].m_Blob[3] == 1));

		render::FinishMaterialCompile(compile, results, isBuilt, "the build failed");

		return true;
	}
} // namespace

TEST_CASE("MaterialCompileOffersNewShadersOnce")
{
	CachedShaders shaders;
	REQUIRE((shaders.Add("first", 0) && shaders.Add("first", 1)));
	render::MaterialCompile compile;
	CHECK(!render::PollMaterialCompile(compile)); // never submitted
	CHECK(compile.m_State == render::MaterialProgramState::EMPTY);

	Submit(compile, shaders, "first", FIRST_VALUE);
	REQUIRE(compile.m_Parameters.size() >= 1);
	CHECK(compile.m_Parameters[0] == FIRST_VALUE); // nothing drew before: in use at once
	CHECK(PollAndBuild(compile, true));
	CHECK(compile.m_State == render::MaterialProgramState::READY);
	CHECK(!PollAndBuild(compile, true)); // already in use
	CHECK(compile.m_State == render::MaterialProgramState::READY);
}

TEST_CASE("TheSameTextWithOtherValuesNeedsNoBuildAndTakesTheValues")
{
	CachedShaders shaders;
	REQUIRE((shaders.Add("first", 0) && shaders.Add("first", 1)));
	render::MaterialCompile compile;
	Submit(compile, shaders, "first", FIRST_VALUE);
	REQUIRE(PollAndBuild(compile, true));

	Submit(compile, shaders, "first", SECOND_VALUE);
	// until the poll says the shaders are the ones in use
	CHECK(compile.m_Parameters[0] == FIRST_VALUE);

	CHECK(!PollAndBuild(compile, true));
	CHECK(compile.m_State == render::MaterialProgramState::READY);
	CHECK(compile.m_Parameters[0] == SECOND_VALUE);
	// A later value edit stays: the submitted block is taken over once.
	render::SetMaterialCompileParameter(compile, 0, material::Vec4{ .x = FIRST_VALUE });
	CHECK(!PollAndBuild(compile, true));
	CHECK(compile.m_Parameters[0] == FIRST_VALUE);
}

TEST_CASE("AFailedMaterialCompileKeepsWhatIsInUse")
{
	CachedShaders shaders;
	REQUIRE((shaders.Add("first", 0) && shaders.Add("first", 1)));
	render::MaterialCompile compile;
	Submit(compile, shaders, "first", FIRST_VALUE);
	REQUIRE(PollAndBuild(compile, true));

	// One part of the new text compiles (cached), the other cannot.
	REQUIRE(shaders.Add("half", 0));
	Submit(compile, shaders, "half", SECOND_VALUE);
	CHECK(!PollAndBuild(compile, true));
	CHECK(compile.m_State == render::MaterialProgramState::FAILED);
	CHECK(!compile.m_Error.empty());
	CHECK(compile.m_Parameters[0] == FIRST_VALUE);

	// Going back to the text in use needs no build.
	Submit(compile, shaders, "first", FIRST_VALUE);
	CHECK(!PollAndBuild(compile, true));
	CHECK(compile.m_State == render::MaterialProgramState::READY);
	CHECK(compile.m_Error.empty());
}

TEST_CASE("AValueEditWhileAnotherTextCompilesLeavesTheBlockInUseAlone")
{
	CachedShaders shaders;
	REQUIRE((shaders.Add("first", 0) && shaders.Add("first", 1)));
	REQUIRE((shaders.Add("second", 0) && shaders.Add("second", 1)));
	render::MaterialCompile compile;
	Submit(compile, shaders, "first", FIRST_VALUE);
	REQUIRE(PollAndBuild(compile, true));

	// Another text: its slot 0 is not the slot 0 of the shaders in use, which stay until the poll.
	Submit(compile, shaders, "second", FIRST_VALUE);
	render::SetMaterialCompileParameter(compile, 0, material::Vec4{ .x = SECOND_VALUE });
	CHECK(compile.m_Parameters[0] == FIRST_VALUE);
	REQUIRE(PollAndBuild(compile, true));
	CHECK(compile.m_Parameters[0] == SECOND_VALUE);
}

TEST_CASE("AFailureBeforeTheSubmitEndsTheOlderOne")
{
	CachedShaders shaders;
	REQUIRE((shaders.Add("first", 0) && shaders.Add("first", 1)));
	REQUIRE((shaders.Add("second", 0) && shaders.Add("second", 1)));
	render::MaterialCompile compile;
	Submit(compile, shaders, "first", FIRST_VALUE);
	REQUIRE(PollAndBuild(compile, true));

	// "second" is ready and not polled yet when the caller's newer request fails.
	Submit(compile, shaders, "second", SECOND_VALUE);
	render::SetMaterialCompileFailure(compile, "the text could not be put together");
	CHECK(!PollAndBuild(compile, true));
	CHECK(compile.m_State == render::MaterialProgramState::FAILED);
	CHECK(compile.m_Error == "the text could not be put together");
	CHECK(compile.m_Parameters[0] == FIRST_VALUE); // of the shaders in use

	// The next submit is followed again.
	Submit(compile, shaders, "second", SECOND_VALUE);
	CHECK(PollAndBuild(compile, true));
	CHECK(compile.m_State == render::MaterialProgramState::READY);
	CHECK(compile.m_Parameters[0] == SECOND_VALUE);
}

TEST_CASE("AFailedBuildIsNotOfferedAgain")
{
	CachedShaders shaders;
	REQUIRE((shaders.Add("first", 0) && shaders.Add("first", 1)));
	REQUIRE((shaders.Add("second", 0) && shaders.Add("second", 1)));
	render::MaterialCompile compile;
	Submit(compile, shaders, "first", FIRST_VALUE);
	REQUIRE(PollAndBuild(compile, true));

	Submit(compile, shaders, "second", SECOND_VALUE);
	CHECK(PollAndBuild(compile, false));
	CHECK(compile.m_State == render::MaterialProgramState::FAILED);
	CHECK(compile.m_Error == "the build failed");
	CHECK(compile.m_Parameters[0] == FIRST_VALUE);
	CHECK(!PollAndBuild(compile, false)); // the next frame does not build it again
	CHECK(compile.m_State == render::MaterialProgramState::FAILED);

	// A compiler failure in between shows its own message; the text that could not be built shows the build's again.
	Submit(compile, shaders, "uncached", SECOND_VALUE);
	CHECK(!PollAndBuild(compile, false));
	CHECK(compile.m_Error != "the build failed");
	Submit(compile, shaders, "second", SECOND_VALUE);
	CHECK(!PollAndBuild(compile, false));
	CHECK(compile.m_Error == "the build failed");

	Submit(compile, shaders, "first", FIRST_VALUE);
	CHECK(!PollAndBuild(compile, false));
	CHECK(compile.m_State == render::MaterialProgramState::READY);
}

TEST_CASE("MaterialCompilePacksWithThePassedAllocatorAndReportsFailure")
{
	CachedShaders shaders;
	render::MaterialCompile compile;
	core::AllocationTracker tracker
	{
		.m_Parent = core::HeapAllocator(),
		.m_Name = "material block",
	};

	const std::vector<material::Vec4> values = { material::Vec4{ .x = FIRST_VALUE } };
	const std::vector<material::ParameterPlace> places = { material::ParameterPlace{} };
	render::SubmitMaterialCompile
	(
		compile,
		*shaders.m_Service,
		material::ShaderRequester::MATERIAL_PROGRAM,
		MATERIAL_NUMBER,
		material::ShaderTarget::SPIRV,
		"first",
		PARTS,
		values,
		places,
		core::TrackingAllocator(tracker)
	);

	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == 1);
	CHECK(core::ReportLeaks(tracker, false) == 0);
	REQUIRE(!compile.m_Parameters.empty());
	CHECK(compile.m_Parameters[0] == FIRST_VALUE);

	alignas(16) u8 memory[4] = {};
	core::Arena arena = core::CreateArenaFromBuffer(memory, sizeof memory);
	render::SubmitMaterialCompile
	(
		compile,
		*shaders.m_Service,
		material::ShaderRequester::MATERIAL_PROGRAM,
		MATERIAL_NUMBER,
		material::ShaderTarget::SPIRV,
		"second",
		PARTS,
		values,
		places,
		core::ArenaAllocator(arena)
	);

	CHECK(compile.m_State == render::MaterialProgramState::FAILED);
	CHECK(compile.m_Parameters[0] == FIRST_VALUE);
}

namespace
{
	constexpr u64 FEED_VERSION = 5;

	// The white texture of a material program exists (a made-up handle), so that no call of a test reaches a device.
	void GiveWhiteTexture(render::MaterialProgram& program)
	{
		program.m_WhiteTexture = { .m_Index = 1, .m_Generation = 1 };
	}

	render::MaterialProgramState SyncOneSlot
	(
		render::MaterialProgram& program,
		render::MaterialFeed& feed,
		render::Device& device,
		CachedShaders& shaders,
		core::Allocator allocator
	)
	{
		const std::vector<f32> parameters = { FIRST_VALUE, 0.0f, 0.0f, 0.0f };
		const std::vector<material::ParameterPlace> places = { material::ParameterPlace{} };

		return render::SyncMaterial
		(
			program,
			feed,
			device,
			*shaders.m_Service,
			MATERIAL_NUMBER,
			FEED_VERSION,
			"float4 Placeholder() { return 0; }",
			parameters,
			places,
			render::AlphaMode::OPAQUE_SURFACE,
			allocator
		);
	}
} // namespace

// A device that takes neither SPIR-V nor DXIL fails every submit the same way: its version counts as seen, or SyncMaterial
// would submit it again, and log the failure, every frame.
TEST_CASE("AMaterialFeedOnADeviceWithoutGeneratedShadersSeesEachVersionOnce")
{
	CachedShaders shaders;
	render::Device device;
	device.m_Backend = render::DeviceBackend::SDL_GPU;
	std::snprintf(device.m_Capabilities.m_Driver, sizeof device.m_Capabilities.m_Driver, "%s", "metal");
	REQUIRE(!render::TakesGeneratedShaders(device));
	render::MaterialProgram program;
	GiveWhiteTexture(program);
	render::MaterialFeed feed;

	const render::MaterialProgramState state = SyncOneSlot(program, feed, device, shaders, core::HeapAllocator());

	CHECK(state == render::MaterialProgramState::FAILED);
	CHECK(!program.m_Compile.m_Error.empty());
	CHECK(feed.m_Version == FEED_VERSION);
}

// A submit that failed for want of memory leaves the version unseen, so the next call submits it again.
TEST_CASE("AMaterialVersionWhoseParameterBlockCouldNotBePackedIsSubmittedAgain")
{
	CachedShaders shaders;
	render::Device device;
	device.m_Backend = render::DeviceBackend::VULKAN;
	REQUIRE(render::TakesGeneratedShaders(device));
	render::MaterialProgram program;
	GiveWhiteTexture(program);
	render::MaterialFeed feed;

	alignas(16) u8 memory[4] = {};
	core::Arena arena = core::CreateArenaFromBuffer(memory, sizeof memory);
	SyncOneSlot(program, feed, device, shaders, core::ArenaAllocator(arena));
	CHECK(program.m_Compile.m_State == render::MaterialProgramState::FAILED);
	CHECK(feed.m_Version == 0);

	SyncOneSlot(program, feed, device, shaders, core::HeapAllocator());
	CHECK(feed.m_Version == FEED_VERSION);
}

// The preview shader is a string no test can run: its divisions are floored as the forward shader's are, so a camera on the
// surface or a view opposite the light gives no NaN pixel.
TEST_CASE("TheMaterialWrapperFloorsTheLengthBeforeNormalizingTheViewAndHalfVectors")
{
	const std::string wrapped = render::WrapMaterialHLSL("", render::AlphaMode::OPAQUE_SURFACE);

	CHECK(wrapped.find("normalize(g_FrameFragment.cameraPosition.xyz - v.worldPosition)") == std::string::npos);
	CHECK(wrapped.find("normalize(view + l)") == std::string::npos);
	CHECK(wrapped.find("toCamera * rsqrt(max(dot(toCamera, toCamera), 1e-8))") != std::string::npos);
	CHECK(wrapped.find("halfSum * rsqrt(max(dot(halfSum, halfSum), 1e-8))") != std::string::npos);
}

// A preview whose renderer was not made has height 0: the camera keeps a square aspect instead of dividing 0 by 0.
TEST_CASE("APreviewCameraOfARendererThatWasNotMadeHasAFiniteView")
{
	render::MaterialPreview preview;
	render::SetPreviewCamera(preview, {});

	for (const f32 value : preview.m_View.m_ViewProjection.m_Values)
	{
		CHECK(std::isfinite(value));
	}
}

// In a dock that is higher than wide the shape takes as much of the width as in a square one: it is not cut at the sides.
TEST_CASE("APreviewHigherThanWideShowsTheWholeShape")
{
	constexpr u32 SIDE = 256;
	const auto widthOfAUnit = [](u32 width, u32 height)
	{
		render::MaterialPreview preview;
		preview.m_Renderer.m_Width = width;
		preview.m_Renderer.m_Height = height;
		render::SetPreviewCamera(preview, {});
		const core::Mat4& matrix = preview.m_View.m_ViewProjection;

		return std::hypot(matrix.m_Values[0], matrix.m_Values[1], matrix.m_Values[2]); // the row that gives x on screen
	};

	const f32 square = widthOfAUnit(SIDE, SIDE);
	CHECK(widthOfAUnit(SIDE, SIDE * 2) == doctest::Approx(square).epsilon(0.001));
	CHECK(widthOfAUnit(SIDE * 2, SIDE) == doctest::Approx(square * 0.5f).epsilon(0.001));
}
