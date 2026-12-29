// Source/Render/Tools/RenderTool.cpp
// PrismLabRender: command-line front end of the renderer. No window, no input: everything is offscreen.
//   --caps                                  print the capabilities of the GPU backend
//   --preview out.png [--shape S] [--size N] [--color r,g,b] [--metallic M] [--roughness R]
//   --golden-check golden.png [--write]     render the golden preview and compare it (exit 77 = skipped: no GPU / shaders)
//   --viewer grid|model.gltf|model.glb [--env sky|file.hdr] [--yaw R] [--pitch R] [--size N] --screenshot out.png
//                                           PBR model viewer: a model lit by an environment (image based lighting)
//   --viewer-golden golden.png [--write]    the viewer's golden image: the built-in material grid in the procedural sky
//   --viewer-studio-golden golden.png [--write]   the material grid in Assets/Studio.exr with HDR bloom
//   --ibl-bench [--env studio|sky|file]   bakes the environment on one thread and on the job system: both times, bytes compared
//   --viewer ... [--env studio|sky|file] [--bloom on|off] [--bloom-intensity f] [--exposure f] [--distance-scale f] [--ibl-size n]
//   --viewer ... --hdr-format auto|rgba16f|rg11b10f   the HDR target of the viewer (auto: rg11b10f on tile GPUs that can
//                                           blend into it, else rgba16f); printed as "hdr format:" with the picture
//   --viewer ... --turntable DIR --frames F  one full orbit of the camera as DIR/frame_0000.png ... (F frames, square, offscreen): the
//                                           source of a video; --yaw is where the orbit starts
//   --scene stress ... --env studio|sky|file [--env-yaw R] [--exposure f] [--background-peak L]
//                                           light the instances with this environment and draw it behind them
//   --scene stress ... --supersample N      render at N times --size and average down to it (1 to 4; the screenshot's anti-aliasing)
//   --scene stress --models a.glb,b.glb    copies of these models (the textured showcase), lit by the studio environment
//                                           (Assets/Studio.exr) when found, unless --no-env or --env is given
//   --no-env                                the showcase is lit by the directional light alone, without the environment
//   --no-tint                               every copy keeps the model's own colours (= --material-variants 1)
//   --material-variants N                   tint variants of the stress scene's materials (1 = the models' own colours; default 32)
//   --env-yaw R                             turns the environment (lighting and backdrop) around the up axis, radians
//   --background-size N                     edge of the backdrop's own cube per face (default 1024; 0 = the lighting cube's mip 0)
//   --background-peak L                     brightest radiance the visible backdrop shows (0 = no limit); the lighting keeps its range
//   --viewer-lights-golden golden.png [--write]   the lit grid (ground, cube) with the sky's sun as a shadow-casting light
//   --viewer-alpha-golden golden.png [--write]    alpha-blended panes over spheres and an alpha-masked card (sorted transparent pass)
//   --viewer-coat-golden golden.png [--write]     texture transforms (UV set, scale, rotation, offset, sampler) and clearcoat
//   --viewer alpha-blend | clearcoat-transform | normal-map | transmission   the scenes for screenshots (normal-map: bumps; --tangents on|off)
//   --viewer-normal-golden golden.png [--write]   the bumps with vertex tangents, checked against the derivative frame too
//   --light model|none|sun|point|spot[,...] direct lights of the viewer: the model's own (default), none, the sun that matches
//                                           the procedural sky (--sun-scale S multiplies its illuminance), a point light, a spot
//                                           light; --shadow on|off, --shadow-size N
//   --viewer lit-grid                       the material grid above a ground plane with a cube (for shadows)
//   --viewer grid|model.glb --bench [--frames F] [--instances N] [--size N] [--screenshot out.png]
//                                           CPU time per frame of the viewer by stage (median, p95) over F frames of an
//                                           orbiting camera; N repeats the model's instances on a lattice
//   --lods N                                simplified levels (meshoptimizer) per primitive of an imported model; the viewer picks one per draw
//   --scene stress [--instances N] [--meshes N] [--frames F] [--screenshot out.png] [--bench] [--animate P]
//   --frame-slots 1|2                       frame slots asked of the device (SDL GPU keeps one)
//   --renderdoc-capture PREFIX              one RenderDoc capture (PREFIX_frameN.rdc) of the frame of --viewer or the last
//                                           frame of --scene stress, through RenderDoc's in-application API (no window, no
//                                           present); the library loads only with this option (PRISMLAB_RENDERDOC_LIBRARY)
//   --msaa 1|2|4|8                          samples per pixel of --preview and --scene stress (default 1; the device may
//                                           give fewer than asked; --occlusion on with more than 1 needs a
//                                           MAX depth resolve); golden checks always draw 1
// --backend vulkan|sdlgpu|direct3d12|sdlgpu-vulkan picks the GPU backend (default: native Vulkan when the probe passes, else
// SDL GPU); --disable-tier bindless,indirect-count,... forces tier fallbacks (native Vulkan); --shaders DIR points at the
// compiled shaders. --caps prints the backend, the device and every tier with its state.
// --stdout-file PATH                    write output and messages to PATH, then EXIT=<code> (an Android app has no console)
// --actual-dir DIR                        golden checks also save the rendered image as DIR/<golden name>.<backend>.png (pass or fail),
//                                         so a run on a device can be pulled and looked at (Tools/Android.py render)

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "SDL3/SDL.h"

#include "GPUTestSupport.h"
#ifdef __ANDROID__
// On Android this file is the SDL main library of a render-only APK: SDL_main.h turns main() into SDL_main(), which SDL's
// Java host calls (Tools/Android.py render). SDL needs that Java VM; a plain executable cannot use SDL on Android.
#include "SDL3/SDL_main.h"
#elif defined(__OHOS__)
// A plain OpenHarmony/HarmonyOS executable (run through hdc shell) has no app entry point; SDL is told that main() is ready.
#define SDL_MAIN_HANDLED
#include "SDL3/SDL_main.h"
#endif
#include "Core/Log.h"
#include "Platform/ProcessArguments.h"
#include "Render/Device.h"
#include "Render/RenderDocCapture.h"
#include "Render/Tools/RenderToolParts.h"

// 1 in a build whose shader step may not skip (Tests/CMakeLists.txt): missing shaders are then a failure, not a skip.
#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	// True when --scene names the stress scene.
	bool IsStressSceneRequested(const render_tool::FormatOptions& options)
	{
		if (options.m_Scene == nullptr)
		{
			return false;
		}

		return std::strcmp(options.m_Scene, "stress") == 0;
	}

	void PrintCapabilities(const render::Device& device)
	{
		const render::Capabilities& caps = device.m_Capabilities;
		std::printf("backend %s | driver %s", render::GetBackendName(device), caps.m_Driver);

		if (device.m_Backend == render::DeviceBackend::VULKAN)
		{
			std::printf
			(
				" | device %s | api %u.%u.%u",
				caps.m_DeviceName,
				(caps.m_ApiVersion >> 22u) & 0x7fu,
				(caps.m_ApiVersion >> 12u) & 0x3ffu,
				caps.m_ApiVersion & 0xfffu
			);
		}

		std::printf
		(
			"\nformats: spirv %d dxil %d | rgba8 %d d32f %d rgba16f %d rgba32f %d | indirect draw %d\n",
			caps.m_SupportsSpirv,
			caps.m_SupportsDxil,
			caps.m_SupportsRgba8Color,
			caps.m_SupportsD32FDepth,
			caps.m_SupportsRgba16FColor,
			caps.m_SupportsRgba32FColor,
			caps.m_SupportsIndirectDraw
		);

		std::printf("multisample counts (colour and depth targets):");

		for (u32 count = render::SINGLE_SAMPLE; count <= render::MAX_SAMPLE_COUNT; count *= 2)
		{
			const bool isSupported = (caps.m_AttachmentSampleCounts & count) != 0;

			if (isSupported)
			{
				std::printf(" %u", count);
			}
		}

		std::printf("\n");
		// whether --occlusion on works with --msaa above 1 (CheckOcclusionSampleCount)
		std::printf("depth resolve MAX (occlusion under MSAA): %d\n", caps.m_SupportsDepthResolveMax);

		if (caps.m_FallbackReason[0] != 0)
		{
			std::printf("native Vulkan not used: %s\n", caps.m_FallbackReason);
		}

		std::printf("tiers (on = probed and not disabled; fallback = probed but --disable-tier; absent = not on this device):\n"
		);

		for (u32 bit = 0; bit < render::DEVICE_TIER_COUNT; ++bit)
		{
			const u32 tier = 1u << bit;
			const bool isProbed = (caps.m_ProbedTiers & tier) != 0;
			const bool isOn = (caps.m_Tiers & tier) != 0;
			const char* state = isProbed ? "fallback" : "absent";

			if (isOn)
			{
				state = "on";
			}

			std::printf("  %-15s %s\n", render::GetTierName(tier), state);
		}
	}

	// --caps: prints the capabilities of the device; exit code 0, or EXIT_SKIPPED without a device.
	int RunCapabilities(const render_tool::FormatOptions& options)
	{
		render::Device device;

		if (!render::CreateDevice
			(
				device,
				{
					.m_Backend = options.m_Backend,
					.m_DisabledTiers = options.m_DisabledTiers,
					.m_IsDebugMode = false,
					.m_FrameSlotCount = options.m_FrameSlotCount,
				}
			))
		{
			std::printf("SKIP: no GPU device: %s\n", SDL_GetError());

			return render_tool::EXIT_SKIPPED;
		}

		PrintCapabilities(device);
		render::DestroyDevice(device);

		return 0;
	}

	// Lets stderr write where stdout writes; not 0 when that fails.
	int DuplicateStdoutToStderr()
	{
#ifdef _WIN32
		return _dup2(_fileno(stdout), _fileno(stderr));
#else
		return dup2(fileno(stdout), fileno(stderr)) < 0 ? 1 : 0;
#endif
	}

	// --stdout-file PATH: the tool's output goes to a file (an Android app has no console), ending with an EXIT= line. The
	// messages of stderr go there too, in the order they are printed. False, with a message, when the file cannot be opened.
	bool RedirectStdoutFile(int argc, char** argv)
	{
		for (int i = 1; i + 1 < argc; ++i)
		{
			if (std::strcmp(argv[i], "--stdout-file") != 0)
			{
				continue;
			}

			if (std::freopen(argv[i + 1], "w", stdout) == nullptr)
			{
				// SDL_Log reaches logcat on Android and stderr elsewhere
				SDL_Log("PrismLabRender: --stdout-file: cannot open %s: %s", argv[i + 1], std::strerror(errno));

				return false;
			}

			// both write to one file, unbuffered so that neither overtakes the other
			std::setvbuf(stdout, nullptr, _IONBF, 0);

			if (DuplicateStdoutToStderr() != 0)
			{
				SDL_Log("PrismLabRender: --stdout-file: messages stay on stderr: %s", std::strerror(errno));
			}
		}

		return true;
	}

	// The mode the options select: capabilities, a golden check, the IBL benchmark, the viewer, a preview or the stress scene.
	int RunMode(const render_tool::FormatOptions& options, int argc, char** argv)
	{
		if (options.m_PrintCapabilities)
		{
			return RunCapabilities(options);
		}

		int goldenCode = 0;

		if (render_tool::TryRunGoldenMode(options, goldenCode))
		{
			return goldenCode;
		}

		if (options.m_IsIBLBenchmark)
		{
			return render_tool::RunIBLBench(options);
		}

		if (options.m_ViewerModel != nullptr)
		{
			if (options.m_IsBenchmark)
			{
				const int benchExit = render_tool::RunViewerBench(options);

				return benchExit;
			}

			const int viewerExit = render_tool::RunViewer(options);

			return viewerExit;
		}

		if (options.m_PreviewPath != nullptr)
		{
			return render_tool::RunPreview(options, options.m_PreviewPath);
		}

		if (IsStressSceneRequested(options))
		{
			return render_tool::RunStressScene(options, render_tool::FirstGPUOnlyStressOption(argc, argv));
		}

		std::fprintf
		(
			stderr,
			"usage: PrismLabRender --caps | --preview out.png | --golden-check g.png [--write] | --scene stress "
			"[--instances N] [--meshes N] [--frames F] [--bench|--screenshot out.png]\n"
		);

		return 2;
	}
} // namespace

namespace render_tool
{
	// --renderdoc-capture: the frame submitted between Begin and End is the one RenderDoc captures. Both do nothing without the
	// option, so the callers need no condition of their own.
	void BeginCapturedFrame(const FormatOptions& options)
	{
		if (options.m_RenderDoc != nullptr)
		{
			render::BeginRenderDocFrame(*options.m_RenderDoc);
		}
	}

	void EndCapturedFrame(const FormatOptions& options)
	{
		if (options.m_RenderDoc == nullptr)
		{
			return;
		}

		if (render::EndRenderDocFrame(*options.m_RenderDoc))
		{
			std::printf("renderdoc capture %s\n", options.m_RenderDoc->m_LastPath);
		}
		else
		{
			std::fprintf(stderr, "PrismLabRender: RenderDoc wrote no capture of the frame\n");
		}
	}

	// The verdict on a run that rendered, taken before the device is destroyed. It fails when the validation layer
	// reported anything (PRISMLAB_VULKAN_VALIDATION=1) or, with planned barriers (PRISMLAB_PLANNED_BARRIERS=1), when a
	// planned transition's layout disagreed with the one the backend tracked. The picture may still be right then.
	bool IsDeviceRunClean(const render::Device& device)
	{
		bool isClean = true;

		if (device.m_PlannedLayoutMismatchCount != 0)
		{
			std::printf
			(
				"FAIL: %u planned transition layout(s) disagreed with the backend\n",
				device.m_PlannedLayoutMismatchCount
			);

			isClean = false;
		}

		const u32 validationMessageCount = render::GetValidationMessageCount(device);

		if (validationMessageCount != 0)
		{
			std::printf("FAIL: the validation layer reported %u message(s)\n", validationMessageCount);

			isClean = false;
		}

		return isClean;
	}

	// The exit code when the shaders cannot be loaded. A folder named with --shaders has to hold them, and a build that requires
	// them (PRISMLAB_HAS_SHADER_BLOBS) has them, so there it is a failure; elsewhere (no DXC) the run is skipped.
	int ReportMissingShaders(const FormatOptions& options)
	{
		if (options.m_ShaderDirectory != nullptr)
		{
			std::printf("FAIL: shaders not loaded from %s (--shaders)\n", options.m_ShaderDirectory);

			return 1;
		}

#if PRISMLAB_HAS_SHADER_BLOBS
		std::printf("FAIL: shaders not loaded, although this build compiles them\n");
		return 1;
#else
		std::printf("SKIP: shaders not compiled (DXC missing?)\n");
		return EXIT_SKIPPED;
#endif
	}

	// Opens the device and loads the shaders; returns EXIT_SKIPPED-compatible failure codes.
	int OpenDeviceAndShaders(const FormatOptions& options, render::Device& device, render::ShaderBlobs& blobs)
	{
		if (!render::CreateDevice
			(
				device,
				{
					.m_Backend = options.m_Backend,
					.m_DisabledTiers = options.m_DisabledTiers,
					.m_IsDebugMode = false,
					.m_FrameSlotCount = options.m_FrameSlotCount,
				}
			))
		{
			std::printf
			(
				"SKIP: no GPU device%s%s\n",
				options.m_Backend ? " for backend " : "",
				options.m_Backend ? options.m_Backend : ""
			);

			return EXIT_SKIPPED;
		}

		char defaultDirectory[512];
		render::DefaultShaderDirectory(defaultDirectory, sizeof defaultDirectory);
		const char* shaderDirectory = options.m_ShaderDirectory ? options.m_ShaderDirectory : defaultDirectory;

		if (!render::LoadShaderBlobs(shaderDirectory, render::UsesSPIRVShaders(device), blobs))
		{
			render::DestroyDevice(device);

			return ReportMissingShaders(options);
		}

		if (render::IsUsingPlannedBarriers(device))
		{
			std::printf("planned barriers: on\n");
		}

		return 0;
	}
} // namespace render_tool

int RunTool(int argc, char** argv)
{
	render_tool::FormatOptions options = render_tool::ParseOptions(argc, argv);

	if (const int usageError = render_tool::CheckUsage(options); usageError != 0)
	{
		return usageError;
	}

	// RenderDoc is opened before any device exists, because it hooks the graphics API when the application starts it.
	render::RenderDocCapture renderDoc;

	if (options.m_RenderDocCapturePath != nullptr)
	{
		const char* const requestedLibrary = std::getenv("PRISMLAB_RENDERDOC_LIBRARY");
		const char* const libraryName = requestedLibrary != nullptr ? requestedLibrary : render::DefaultRenderDocLibraryName();
		const render::RenderDocStatus status =
			render::OpenRenderDocCapture(renderDoc, libraryName, options.m_RenderDocCapturePath);

		if (status != render::RenderDocStatus::OK)
		{
			std::fprintf
			(
				stderr,
				"PrismLabRender: --renderdoc-capture: %s (%s; PRISMLAB_RENDERDOC_LIBRARY names another)\n",
				render::GetRenderDocStatusName(status),
				libraryName
			);

			return 1;
		}

		options.m_RenderDoc = &renderDoc;
	}

	const int code = RunMode(options, argc, argv);

	if (options.m_RenderDoc != nullptr && code == 0 && renderDoc.m_CaptureCount == 0)
	{
		std::fprintf
		(
			stderr,
			"PrismLabRender: --renderdoc-capture captured no frame: it takes the --screenshot picture of --viewer or the last "
			"frame of --scene stress\n"
		);

		return 1;
	}

	return code;
}

int main(int argc, char** argv)
{
#ifdef __OHOS__
	SDL_SetMainReady();
#endif

	// --stdout-file PATH: the tool's output goes to a file (an Android app has no console), ending with an EXIT= line.
	// It takes argv as it came, because freopen reads a path in the system's code page.
	if (!RedirectStdoutFile(argc, argv))
	{
		return 2;
	}

	std::vector<std::string> arguments = platform::ReadUTF8Arguments(argc, argv);
	std::vector<char*> argumentTexts;

	for (std::string& argument : arguments)
	{
		argumentTexts.push_back(argument.data());
	}

	const int argumentCount = static_cast<int>(argumentTexts.size());
	argumentTexts.push_back(nullptr); // argv ends with a null pointer
	const int code = RunTool(argumentCount, argumentTexts.data());
	std::printf("EXIT=%d\n", code);
	std::fflush(stdout);

	return code;
}
