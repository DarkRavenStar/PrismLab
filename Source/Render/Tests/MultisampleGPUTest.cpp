// Source/Render/Tests/MultisampleGPUTest.cpp
// Multisample anti-aliasing (MSAA) on a device, per backend:
//   - the device reports its attachment sample counts, one sample always among them;
//   - a 4-sample colour is cleared and resolved into a single-sample texture, with no shader.
//     Every resolved pixel holds the clear colour (Vulkan's resolve attachment, SDL GPU's STOREOP_RESOLVE).
//     The samples themselves are never read back.
//   - the material preview through the renderer at one sample and at 4, with a transparent background and an opaque sphere.
//     Only the 4-sample picture has edge pixels between the two (partly covered pixels averaged by the resolve).
//     Both pictures agree everywhere else.
//
// Skips:
//   - Exit code 77 (skip) without a device or without shader blobs where the build may lack them.
//   - A device without 4 samples skips the sections that need them.

#include <cstdio>
#include <cstdlib>
#include <vector>

#include "GPUTestSupport.h"

#include "Jobs/JobSystem.h"
#include "Render/Device.h"
#include "Render/MaterialPreview.h"
#include "Render/Renderer.h"

namespace rg = render;

// 1 where the build has to make the shader blobs (Tests/CMakeLists.txt).
#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	constexpr bool ARE_SHADER_BLOBS_REQUIRED = PRISMLAB_HAS_SHADER_BLOBS != 0;
	// CTest SKIP_RETURN_CODE (GPUTestSupport.h)
	constexpr int EXIT_SKIPPED = rg::gputest::EXIT_SKIPPED;
	constexpr u32 TEST_WORKER_COUNT = 2; // workers of the test's own job system
	constexpr u32 MULTISAMPLE_COUNT = rg::DEFAULT_VIEW_SAMPLE_COUNT;
	constexpr u32 CLEAR_TARGET_SIZE = 32;
	constexpr u32 PREVIEW_SIZE = 128;
	constexpr u32 BYTES_PER_PIXEL = 4; // RGBA8
	constexpr u32 ALPHA_CHANNEL = 3;
	constexpr u8 OPAQUE_ALPHA = 255;
	// the clear colour of the resolve section and its 8-bit values (round to nearest; x.5 may round either way)
	constexpr f32 CLEAR_COLOR[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
	constexpr u8 CLEAR_BYTES[4] = { 64, 128, 191, 255 };
	constexpr int CLEAR_TOLERANCE = 1; // one step of 8 bits: the rounding of 0.5 * 255
	// A resolve averages 4 samples, so an edge pixel is 1/4, 2/4 or 3/4 covered; a picture of a sphere this size has dozens.
	constexpr u32 MINIMUM_EDGE_PIXELS = 16;
	// Inside the sphere and on the background the two pictures agree up to rounding; they differ only along the edge.
	constexpr u32 PICTURE_BAD_PIXEL_DIFFERENCE = 8;
	constexpr f64 PICTURE_MAX_BAD_FRACTION = 0.05;
	u32 g_FailureCount = 0;
	bool g_HasSkippedSection = false;

	void Check(bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		g_FailureCount += ok ? 0u : 1u;
	}

	void SkipSection(const char* why)
	{
		std::printf("  skipped: %s\n", why);
		g_HasSkippedSection = true;
	}

	// For a section that found no shader blob: a failed check where the build has to make them, else a skipped section.
	void ReportMissingShaderBlobs()
	{
		if constexpr (ARE_SHADER_BLOBS_REQUIRED)
		{
			Check(false, "shader blobs of this build");
		}
		else
		{
			SkipSection("shader blobs not built here (they need DXC)");
		}
	}

	bool IsMultisampleSupported(const rg::Device& device)
	{
		return (device.m_Capabilities.m_AttachmentSampleCounts & MULTISAMPLE_COUNT) != 0;
	}

	// Pixels whose every channel is within CLEAR_TOLERANCE of CLEAR_BYTES.
	u32 CountClearPixels(const std::vector<u8>& rgba)
	{
		u32 count = 0;

		for (size_t pixel = 0; pixel + BYTES_PER_PIXEL <= rgba.size(); pixel += BYTES_PER_PIXEL)
		{
			bool isClear = true;

			for (u32 channel = 0; channel < BYTES_PER_PIXEL; ++channel)
			{
				const int difference = static_cast<int>(rgba[pixel + channel]) - static_cast<int>(CLEAR_BYTES[channel]);
				isClear &= std::abs(difference) <= CLEAR_TOLERANCE;
			}

			count += isClear ? 1u : 0u;
		}

		return count;
	}

	// Pixels neither transparent nor opaque: partly covered by the sphere.
	u32 CountEdgePixels(const std::vector<u8>& rgba)
	{
		u32 count = 0;

		for (size_t pixel = 0; pixel + BYTES_PER_PIXEL <= rgba.size(); pixel += BYTES_PER_PIXEL)
		{
			const u8 alpha = rgba[pixel + ALPHA_CHANNEL];
			const bool isPartlyCovered = alpha != 0 && alpha != OPAQUE_ALPHA;
			count += isPartlyCovered ? 1u : 0u;
		}

		return count;
	}

	void CheckSampleCounts(const rg::Device& device)
	{
		std::printf("sample counts\n");
		const u32 supported = device.m_Capabilities.m_AttachmentSampleCounts;
		std::printf("  colour and depth targets: 0x%x\n", supported);
		Check((supported & rg::SINGLE_SAMPLE) != 0, "one sample is always among the supported counts");
		const u32 chosen = rg::ChooseSampleCount(MULTISAMPLE_COUNT, supported);
		Check((supported & chosen) != 0, "the count chosen for a view is one the device supports");
	}

	// Records one frame that clears `samples` and resolves it into `resolved`, and reads `resolved` back.
	bool ClearAndResolve(rg::Device& device, rg::TextureHandle samples, rg::TextureHandle resolved, std::vector<u8>& rgba)
	{
		if (!rg::BeginFrame(device))
		{
			return false;
		}

		rg::RenderPassDesc pass;
		pass.m_DebugName = "ClearAndResolve";
		pass.m_ColorCount = 1;
		pass.m_Colors[0] =
		{
			.m_Texture = samples,
			.m_ClearColor = { CLEAR_COLOR[0], CLEAR_COLOR[1], CLEAR_COLOR[2], CLEAR_COLOR[3] },
			.m_LoadOp = rg::LoadOp::CLEAR,
			.m_StoreOp = rg::StoreOp::DONT_CARE, // only the resolve leaves the pass
			.m_ResolveTexture = resolved,
		};

		const bool isPassBegun = rg::BeginRenderPass(device, pass);

		if (isPassBegun)
		{
			rg::EndRenderPass(device);
		}

		const bool isFrameEnded = rg::EndFrame(device, resolved, &rgba);

		return isPassBegun && isFrameEnded;
	}

	void CheckClearResolve(rg::Device& device)
	{
		std::printf("clear and resolve, %u samples\n", MULTISAMPLE_COUNT);

		if (!IsMultisampleSupported(device))
		{
			SkipSection("the device has no 4-sample colour and depth targets");

			return;
		}

		const rg::TextureHandle samples = rg::CreateTexture
		(
			device,
			{
				.m_DebugName = "MultisampleColor",
				.m_Width = CLEAR_TARGET_SIZE,
				.m_Height = CLEAR_TARGET_SIZE,
				.m_Format = rg::TextureFormat::RGBA8,
				.m_IsTransient = true,
				.m_SampleCount = MULTISAMPLE_COUNT,
			}
		);

		const rg::TextureHandle resolved = rg::CreateTexture
		(
			device,
			{
				.m_DebugName = "Resolved",
				.m_Width = CLEAR_TARGET_SIZE,
				.m_Height = CLEAR_TARGET_SIZE,
				.m_Format = rg::TextureFormat::RGBA8,
			}
		);

		const bool areCreated = !core::IsNullHandle(samples) && !core::IsNullHandle(resolved);
		Check(areCreated, "a 4-sample colour and its single-sample resolve target");

		if (areCreated)
		{
			std::vector<u8> rgba;
			Check(ClearAndResolve(device, samples, resolved, rgba), "the frame cleared, resolved and read back");
			const u32 pixelCount = CLEAR_TARGET_SIZE * CLEAR_TARGET_SIZE;
			Check(rgba.size() == static_cast<size_t>(pixelCount) * BYTES_PER_PIXEL, "the resolved picture has every pixel");
			Check(CountClearPixels(rgba) == pixelCount, "every resolved pixel holds the clear colour");

			// Neither API copies samples to a buffer: the device refuses the readback, EndFrame says so and empties the
			// destination (which holds a byte beforehand, so an untouched one shows).
			std::vector<u8> refused = { OPAQUE_ALPHA };
			const bool isFrameBegun = rg::BeginFrame(device);
			const bool isRefusedDelivered = isFrameBegun && rg::EndFrame(device, samples, &refused);
			Check(isFrameBegun && !isRefusedDelivered && refused.empty(), "a multisampled texture is never read back");
		}

		rg::DestroyTexture(device, samples);
		rg::DestroyTexture(device, resolved);
	}

	// The preview sphere on a transparent background at `requestedSampleCount`; false when it could not be drawn.
	bool RenderPreviewSphere
	(
		rg::Device& device,
		const rg::ShaderBlobs& blobs,
		jobs::JobSystem& jobSystem,
		u32 requestedSampleCount,
		std::vector<u8>& rgba,
		u32& sampleCount
	)
	{
		rg::MaterialPreview preview;
		const bool isCreated =
			rg::CreateMaterialPreview(preview, device, blobs, PREVIEW_SIZE, { .m_Jobs = &jobSystem }, requestedSampleCount);

		if (!isCreated)
		{
			return false;
		}

		preview.m_View.m_ClearColor[ALPHA_CHANNEL] = 0.0f; // the shader writes alpha 1: coverage shows in the alpha
		sampleCount = preview.m_Renderer.m_SampleCount;
		const bool isRendered = rg::RenderPreview(preview, rgba);
		rg::DestroyMaterialPreview(preview);

		return isRendered;
	}

	void CheckRendererResolve(rg::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("material preview, 1 and %u samples\n", MULTISAMPLE_COUNT);
		rg::ShaderBlobs blobs;

		if (!rg::LoadShaderBlobs(shaderDirectory, rg::UsesSPIRVShaders(device), blobs))
		{
			ReportMissingShaderBlobs();

			return;
		}

		std::vector<u8> single;
		u32 singleCount = 0;
		const bool isSingleRendered = RenderPreviewSphere(device, blobs, jobSystem, rg::SINGLE_SAMPLE, single, singleCount);
		Check(isSingleRendered, "one sample: rendered");
		Check(singleCount == rg::SINGLE_SAMPLE, "one sample: the renderer took one");
		Check(CountEdgePixels(single) == 0, "one sample: every pixel is either sphere or background");

		if (!IsMultisampleSupported(device))
		{
			SkipSection("the device has no 4-sample colour and depth targets");

			return;
		}

		std::vector<u8> multisampled;
		u32 multisampledCount = 0;
		const bool isMultisampleRendered =
			RenderPreviewSphere(device, blobs, jobSystem, MULTISAMPLE_COUNT, multisampled, multisampledCount);

		Check(isMultisampleRendered, "4 samples: rendered");
		Check(multisampledCount == MULTISAMPLE_COUNT, "4 samples: the renderer took 4");
		const u32 edgePixels = CountEdgePixels(multisampled);
		std::printf("  edge pixels with partial coverage: %u\n", edgePixels);
		Check(edgePixels >= MINIMUM_EDGE_PIXELS, "4 samples: the resolve averaged partly covered edge pixels");

		const rg::gputest::PictureDifference difference =
			rg::gputest::ComparePictures(single, multisampled, PICTURE_BAD_PIXEL_DIFFERENCE);

		std::printf("  1 against 4 samples: mean %.3f, bad fraction %.4f\n", difference.m_Mean, difference.m_BadFraction);
		Check(difference.m_BadFraction <= PICTURE_MAX_BAD_FRACTION, "the two pictures differ only along the edge");
	}

	// A message count proves something only where the layer counts: native Vulkan with the validation layer active (SDL GPU
	// always reports 0). Elsewhere the check is not made and not counted as passed.
	void CheckValidation(const rg::Device& device)
	{
		std::printf("validation layer\n");

		if (!rg::IsValidationActive(device))
		{
			std::printf("  not checked: the validation layer is not active on this device\n");

			return;
		}

		const u32 validationMessages = rg::GetValidationMessageCount(device);
		std::printf("  messages: %u\n", validationMessages);
		Check(validationMessages == 0, "the validation layer reported nothing");
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	rg::gputest::CommonOptions options;

	for (int i = 1; i < argc; ++i)
	{
		rg::gputest::ParseCommonOption(argc, argv, i, options);
	}

	rg::Device device;

	if (!rg::gputest::CreateTestDevice(device, options))
	{
		return EXIT_SKIPPED;
	}

	std::printf("MSAA on %s\n", rg::GetBackendName(device));
	char shaderDirectory[512];
	rg::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
	CheckSampleCounts(device);
	CheckClearResolve(device);
	{
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		CheckRendererResolve(device, shaderDirectory, jobSystem);
	}
	CheckValidation(device);
	rg::DestroyDevice(device);
	const int exitCode = rg::gputest::FinishTest(g_FailureCount);

	if (exitCode == 0 && g_HasSkippedSection)
	{
		std::printf("SKIP: at least one section did not run\n");

		return EXIT_SKIPPED;
	}

	return exitCode;
}
