// Source/Render/Tests/MSDFTextGPUTest.cpp
// Golden test of the MSDF text path at three zoom levels (0.25x, 1x, 8x) on the supported GPU backends.
//
// Three checks per scene:
//   - The CPU reference (ui::RasterizeTextQuads) against the stored golden PNG.
//   - The GPU image against the same golden.
//   - The GPU image against the CPU reference.
//
// Goldens:
//   - They are written from the CPU reference, so they do not depend on a backend.
//   - The GPU is compared with a tolerance (rasterisation, filtering and derivatives round differently).
//
// Usage:
// PrismLabRenderTextGPUTests [--backend vulkan|sdlgpu|direct3d12|sdlgpu-vulkan] [--golden-dir DIR] [--write] [--out DIR]
// [--font FILE]
//   exit 0 = pass, 1 = fail, 77 = skipped (no GPU, or no shaders where the build is allowed to lack them)

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "SDL3/SDL.h"

#include "GPUTestSupport.h"

#include "Jobs/JobSystem.h"
#include "Render/Device.h"
#include "Render/Renderer.h"
#include "Render/UI/MSDFTextRenderer.h"
#include "UI/MSDFText.h"

namespace r = render;

// 1 where the build has to make the shader blobs (Tests/CMakeLists.txt): missing shaders then fail the run, not skip it.
#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	constexpr bool ARE_SHADER_BLOBS_REQUIRED = PRISMLAB_HAS_SHADER_BLOBS != 0;
	// CTest SKIP_RETURN_CODE (GPUTestSupport.h)
	constexpr int EXIT_SKIPPED = render::gputest::EXIT_SKIPPED;
	constexpr u32 ATLAS_WORKERS = 3;
	constexpr f32 UI_FONT_SIZE = 16.0f; // world size of node text; the zoom scales it
	// GPU against golden / CPU: filtering precision and derivatives from 2x2 pixel quads allow small differences.
	constexpr f64 GPU_MAX_MEAN_ERROR = 0.3;
	constexpr u32 GPU_BAD_PIXEL_DIFFERENCE = 16;
	constexpr f64 GPU_MAX_BAD_FRACTION = 0.002;
	// CPU reference against golden: only compiler differences in float rounding.
	constexpr f64 CPU_MAX_MEAN_ERROR = 0.2;
	constexpr u32 CPU_BAD_PIXEL_DIFFERENCE = 12;
	constexpr f64 CPU_MAX_BAD_FRACTION = 0.002;

	struct Scene
	{
		const char* m_Name;
		f32 m_Zoom;
		u32 m_Width;
		u32 m_Height;
		const char* m_Text;
		bool m_HasEffects; // outline and shadow (the large scene shows them)
	};

	constexpr Scene SCENES[] =
	{
		{
			.m_Name = "MSDFTextZoom0_25x",
			.m_Zoom = 0.25f,
			.m_Width = 192,
			.m_Height = 40,
			.m_Text = "Base Color  Roughness  Metallic",
			.m_HasEffects = false,
		},
		{
			.m_Name = "MSDFTextZoom1x",
			.m_Zoom = 1.0f,
			.m_Width = 320,
			.m_Height = 56,
			.m_Text = "Base Color 0.50  Roughness",
			.m_HasEffects = false,
		},
		{
			.m_Name = "MSDFTextZoom8x",
			.m_Zoom = 8.0f,
			.m_Width = 256,
			.m_Height = 192,
			.m_Text = "Ag",
			.m_HasEffects = true,
		},
	};

	const f32 BACKGROUND[4] = { 0.12f, 0.13f, 0.16f, 1.0f };
	constexpr u32 TEXT_COLOR = 0xfff2f2f2u; // ABGR

	struct Options
	{
		render::gputest::CommonOptions m_Common; // --backend
		std::string m_GoldenDir;
		std::string m_OutDirectory;
		std::string m_FontPath;
		bool m_ShouldWrite = false;
	};

	bool LoadPNG(const std::string& path, std::vector<u8>& rgba, u32& width, u32& height)
	{
		SDL_Surface* loaded = SDL_LoadPNG(path.c_str());

		if (loaded == nullptr)
		{
			return false;
		}

		SDL_Surface* converted = SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32);
		SDL_DestroySurface(loaded);

		if (converted == nullptr)
		{
			return false;
		}

		width = static_cast<u32>(converted->w);
		height = static_cast<u32>(converted->h);
		rgba.resize(static_cast<size_t>(width) * height * 4);

		for (u32 y = 0; y < height; ++y)
		{
			std::memcpy
			(
				rgba.data() + static_cast<size_t>(y) * width * 4,
				static_cast<const u8*>(converted->pixels) +
					static_cast<size_t>(y) * converted->pitch,
				static_cast<size_t>(width) * 4
			);
		}

		SDL_DestroySurface(converted);

		return true;
	}

	bool LoadFile(const std::string& path, std::vector<u8>& bytes)
	{
		size_t size = 0;
		void* data = SDL_LoadFile(path.c_str(), &size);

		if (data == nullptr)
		{
			return false;
		}

		bytes.assign(static_cast<const u8*>(data), static_cast<const u8*>(data) + size);
		SDL_free(data);

		return true;
	}

	ui::TextStyle StyleOf(const Scene& scene)
	{
		ui::TextStyle style;

		if (scene.m_HasEffects)
		{
			style.m_OutlineWidth = 0.03f;
			style.m_OutlineColor[0] = 0.10f;
			style.m_OutlineColor[1] = 0.45f;
			style.m_OutlineColor[2] = 0.90f;
			style.m_ShadowOffsetX = 0.04f;
			style.m_ShadowOffsetY = 0.05f;
			style.m_ShadowSoftness = 0.02f;
		}

		return style;
	}

	std::vector<ui::TextVertex> LayoutScene(const ui::MSDFAtlas& atlas, const Scene& scene, const ui::TextStyle& style)
	{
		std::vector<ui::TextVertex> vertices;
		const f32 pixelsPerEm = UI_FONT_SIZE * scene.m_Zoom;
		const f32 baseline = static_cast<f32>(scene.m_Height) * 0.62f;
		ui::AppendTextQuads
		(
			atlas,
			scene.m_Text,
			pixelsPerEm,
			6.0f,
			baseline,
			TEXT_COLOR,
			ui::StyleReachEm(ui::ClampTextStyle(atlas, style)),
			vertices
		);

		return vertices;
	}

	std::vector<u8> RenderOnCPU(const ui::MSDFAtlas& atlas, const Scene& scene)
	{
		const ui::TextStyle style = StyleOf(scene);
		std::vector<u8> image(static_cast<size_t>(scene.m_Width) * scene.m_Height * 4);

		for (size_t p = 0; p < static_cast<size_t>(scene.m_Width) * scene.m_Height; ++p)
		{
			for (u32 c = 0; c < 4; ++c)
			{
				image[p * 4 + c] = static_cast<u8>(std::lround(BACKGROUND[c] * 255.0f));
			}
		}

		ui::RasterizeTextQuads(atlas, style, LayoutScene(atlas, scene, style), scene.m_Width, scene.m_Height, image.data());

		return image;
	}

	// True when some pixel differs from the background RenderOnCPU starts from: a picture without text is a blank atlas
	// or a broken layout and must never become a golden.
	bool HasNonBackgroundPixel(const std::vector<u8>& image)
	{
		for (size_t p = 0; p + 3 < image.size(); p += 4)
		{
			for (u32 c = 0; c < 4; ++c)
			{
				if (image[p + c] != static_cast<u8>(std::lround(BACKGROUND[c] * 255.0f)))
				{
					return true;
				}
			}
		}

		return false;
	}

	bool RenderOnGPU(
		render::Device& device,
		render::MSDFTextRenderer& renderer,
		const ui::MSDFAtlas& atlas,
		const Scene& scene,
		std::vector<u8>& pixels
	)
	{
		const render::TextureHandle target = render::CreateTexture
		(
			device,
			{
				.m_DebugName = "TextTarget",
				.m_Width = scene.m_Width,
				.m_Height = scene.m_Height,
				.m_Format = render::TextureFormat::RGBA8,
			}
		);

		if (core::IsNullHandle(target) || !render::BeginFrame(device))
		{
			return false;
		}

		const ui::TextStyle style = StyleOf(scene);
		const bool drawn = r::DrawMSDFText
		(
			renderer,
			target,
			BACKGROUND,
			LayoutScene(atlas, scene, style),
			style,
			scene.m_Width,
			scene.m_Height
		);

		const bool ended = render::EndFrame(device, target, &pixels);
		render::DestroyTexture(device, target);

		return drawn && ended && pixels.size() == static_cast<size_t>(scene.m_Width) * scene.m_Height * 4;
	}

	using Difference = render::gputest::PictureDifference;

	bool Check(const char* what, const Scene& scene, const Difference& difference, f64 maxMean, f64 maxBad)
	{
		const bool ok = difference.m_Mean <= maxMean && difference.m_BadFraction <= maxBad;
		std::printf
		(
			"  %-26s %-24s mean %.3f (max %.2f), off %.3f %% (max %.2f %%), worst %u -> %s\n",
			scene.m_Name,
			what,
			difference.m_Mean,
			maxMean,
			difference.m_BadFraction * 100.0,
			maxBad * 100.0,
			difference.m_MaxDifference,
			ok ? "PASS" : "FAIL"
		);

		return ok;
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	Options options;
#ifdef PRISMLAB_TEST_FONT
	options.m_FontPath = PRISMLAB_TEST_FONT;
#endif
#ifdef PRISMLAB_TEXT_GOLDEN_DIR
	options.m_GoldenDir = PRISMLAB_TEXT_GOLDEN_DIR;
#endif
	for (int i = 1; i < argc; ++i)
	{
		const bool hasValue = i + 1 < argc;

		if (std::strcmp(argv[i], "--backend") == 0 && hasValue)
		{
			options.m_Common.m_Backend = argv[++i];
		}
		else if (std::strcmp(argv[i], "--golden-dir") == 0 && hasValue)
		{
			options.m_GoldenDir = argv[++i];
		}
		else if (std::strcmp(argv[i], "--out") == 0 && hasValue)
		{
			options.m_OutDirectory = argv[++i];
		}
		else if (std::strcmp(argv[i], "--font") == 0 && hasValue)
		{
			options.m_FontPath = argv[++i];
		}
		else if (std::strcmp(argv[i], "--write") == 0)
		{
			options.m_ShouldWrite = true;
		}
	}

	std::vector<u8> fontBytes;

	if (!LoadFile(options.m_FontPath, fontBytes))
	{
		std::printf("FAIL: font %s not readable\n", options.m_FontPath.c_str());

		return 1;
	}

	ui::MSDFAtlas atlas;
	{
		jobs::JobSystem jobSystem(ATLAS_WORKERS);

		if (!ui::BuildMSDFAtlas
			(
				fontBytes.data(),
				fontBytes.size(),
				ui::FontSettings{},
				&jobSystem,
				atlas,
				core::HeapAllocator()
			))
		{
			std::printf("FAIL: atlas generation\n");

			return 1;
		}
	}
	std::printf("atlas %ux%u, %zu glyphs\n", atlas.m_Width, atlas.m_Height, atlas.m_Glyphs.size());

	bool ok = true;
	std::vector<std::vector<u8>> cpuImages;

	for (const Scene& scene : SCENES)
	{
		cpuImages.push_back(RenderOnCPU(atlas, scene));
		const std::string goldenPath = options.m_GoldenDir + "/" + scene.m_Name + ".png";

		if (options.m_ShouldWrite)
		{
			if (!HasNonBackgroundPixel(cpuImages.back()))
			{
				std::printf("FAIL: the CPU picture of %s has no text pixel, golden not written\n", scene.m_Name);

				ok = false;
				continue;
			}

			ok &= render::gputest::SavePNG(goldenPath, cpuImages.back(), scene.m_Width, scene.m_Height);

			std::printf("golden written to %s\n", goldenPath.c_str());
			continue;
		}

		std::vector<u8> golden;
		u32 width = 0;
		u32 height = 0;

		if (!LoadPNG(goldenPath, golden, width, height) || width != scene.m_Width || height != scene.m_Height)
		{
			std::printf("FAIL: golden %s missing or not %ux%u\n", goldenPath.c_str(), scene.m_Width, scene.m_Height);

			ok = false;
			continue;
		}

		ok &= Check
		(
			"CPU reference vs golden",
			scene,
			render::gputest::ComparePictures(cpuImages.back(), golden, CPU_BAD_PIXEL_DIFFERENCE),
			CPU_MAX_MEAN_ERROR,
			CPU_MAX_BAD_FRACTION
		);
	}

	if (options.m_ShouldWrite)
	{
		return ok ? 0 : 1;
	}

	render::Device device;

	if (!render::gputest::CreateTestDevice(device, options.m_Common))
	{
		return ok ? EXIT_SKIPPED : 1;
	}

	char shaderDirectory[512];
	render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
	render::MSDFTextRenderer renderer;

	if (!render::CreateMSDFTextRenderer(device, shaderDirectory, atlas, render::TextureFormat::RGBA8, renderer))
	{
		std::printf
		(
			"%s: MSDF text shaders missing (no DXC) or pipeline not available\n",
			ARE_SHADER_BLOBS_REQUIRED ? "FAIL" : "SKIP"
		);

		render::DestroyDevice(device);

		return ok && !ARE_SHADER_BLOBS_REQUIRED ? EXIT_SKIPPED : 1;
	}

	std::printf("MSDF text on %s\n", render::GetBackendName(device));

	for (size_t s = 0; s < std::size(SCENES); ++s)
	{
		const Scene& scene = SCENES[s];
		std::vector<u8> gpu;

		if (!RenderOnGPU(device, renderer, atlas, scene, gpu))
		{
			std::printf("FAIL: %s did not render\n", scene.m_Name);
			ok = false;
			continue;
		}

		if (!options.m_OutDirectory.empty())
		{
			render::gputest::SavePNG
			(
				options.m_OutDirectory + "/" + scene.m_Name + "." + render::GetBackendName(device) + ".png",
				gpu,
				scene.m_Width,
				scene.m_Height
			);
		}

		std::vector<u8> golden;
		u32 width = 0;
		u32 height = 0;
		const std::string goldenPath = options.m_GoldenDir + "/" + scene.m_Name + ".png";

		if (LoadPNG(goldenPath, golden, width, height) && width == scene.m_Width && height == scene.m_Height)
		{
			ok &= Check
			(
				"GPU vs golden",
				scene,
				render::gputest::ComparePictures(gpu, golden, GPU_BAD_PIXEL_DIFFERENCE),
				GPU_MAX_MEAN_ERROR,
				GPU_MAX_BAD_FRACTION
			);
		}

		ok &= Check
		(
			"GPU vs CPU reference",
			scene,
			render::gputest::ComparePictures(gpu, cpuImages[s], GPU_BAD_PIXEL_DIFFERENCE),
			GPU_MAX_MEAN_ERROR,
			GPU_MAX_BAD_FRACTION
		);
	}

	render::DestroyMSDFTextRenderer(renderer);
	render::DestroyDevice(device);
	std::printf("%s\n", ok ? "PASS" : "FAIL");

	return ok ? 0 : 1;
}
