// Source/Render/Tools/RenderTool.cpp
// prismlab_render: command-line front end of the renderer. No window, no input: everything is offscreen.
//   --caps                                  print the capabilities of the GPU backend
//   --preview out.png [--shape S] [--size N] [--color r,g,b] [--metallic M] [--roughness R]
//   --golden-check golden.png [--write]     render the golden preview and compare it (exit 77 = skipped: no GPU / shaders)
//   --viewer grid|model.gltf|model.glb [--env sky|file.hdr] [--yaw R] [--pitch R] [--size N] --screenshot out.png
//                                           PBR model viewer: a model lit by an environment (image based lighting)
//   --viewer-golden golden.png [--write]    the viewer's golden image: the built-in material grid in the procedural sky
//   --viewer-studio-golden golden.png [--write]   the material grid in Assets/studio.exr with HDR bloom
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
//                                           (Assets/studio.exr) when found, unless --no-env or --env is given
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

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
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
// A plain OpenHarmony executable (run through hdc shell) has no app entry point; SDL is told that main() is ready.
#define SDL_MAIN_HANDLED
#include "SDL3/SDL_main.h"
#endif
#include "Core/Log.h"
#include "Jobs/JobSystem.h"
#include "Platform/FileRead.h"
#include "Platform/ProcessArguments.h"
#include "Profile/Profile.h"
#include "Render/Cull.h"
#include "Render/Device.h"
#include "Render/FrameGraph/FrameGraph.h"
#include "Render/GLTFImport.h"
#include "Render/GPUCuller.h"
#include "Render/IBL.h"
#include "Render/ImageDecode.h"
#include "Render/MaterialPreview.h"
#include "Render/ModelImages.h"
#include "Render/ModelShowcase.h"
#include "Render/ModelViewer.h"
#include "Render/ParticleSystem.h"
#include "Render/RenderDocCapture.h"
#include "Render/Renderer.h"
#include "Render/SceneColorAtlas.h"
#include "Render/StressScene.h"
#include "Render/Tangents.h"

// 1 in a build whose shader step may not skip (Tests/CMakeLists.txt): missing shaders are then a failure, not a skip.
#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	constexpr int EXIT_SKIPPED = render::gputest::EXIT_SKIPPED; // CTest SKIP_RETURN_CODE
	constexpr u32 GOLDEN_SIZE = 256;
	// Golden images are drawn with one sample per pixel whatever --msaa says: where a multisampled edge pixel lands depends on
	// the device's sample positions and resolve, which the APIs leave to the vendor, so a 4x golden would differ per GPU.
	constexpr u32 GOLDEN_SAMPLE_COUNT = render::SINGLE_SAMPLE;
	constexpr f32 GOLDEN_YAW = 0.6f;
	// Golden comparison tolerance: D3D12 and Vulkan rasterize and round differently at triangle edges and in the pow() of the
	// shader, so the image is compared statistically, not bit for bit.
	constexpr f64 GOLDEN_MAX_MEAN_ERROR = 1.0; // mean absolute channel difference (0..255)
	// a pixel is "off" when any channel differs by more than this
	constexpr u32 GOLDEN_BAD_PIXEL_DIFFERENCE = 12;
	constexpr f64 GOLDEN_MAX_BAD_FRACTION = 0.005; // at most 0.5 % of the pixels may be off
	// --actual-dir: where golden checks save the image they rendered ("" = only on failure, next to the golden)
	std::string g_ActualDirectory;
	constexpr u32 TOOL_WORKER_COUNT = 2; // workers of the tool's own job system
	constexpr u32 BENCH_WARMUP_FRAMES = 3;
	// radians; the visible set changes a little every frame
	constexpr f32 BENCH_ORBIT_PER_FRAME = 0.01f;
	constexpr u32 MAX_INSTANCE_COUNT = 1000000; // the largest scene --instances may ask for
	// the largest value of the other count options (--particles, --meshes, --material-variants, --frames)
	constexpr u32 MAX_COUNT_OPTION = 1u << 20;
	// the largest --lods (levels per primitive of an imported model)
	constexpr u32 MAX_LOD_COUNT_OPTION = 16;
	// the largest side of --size, --ibl-size, --background-size and --shadow-size: no desktop GPU creates a larger texture
	constexpr u32 MAX_SIZE_OPTION = render::MAX_DECODED_IMAGE_SIDE;

	// The visible backdrop of a showcase picture: the source seen directly, so its cube is larger than the lighting's (an equirectangular
	// file of 2048 pixels across has about 512 per cube face; 1024 keeps every pixel of it and lets the sampler interpolate).
	constexpr u32 SHOWCASE_BACKGROUND_CUBE_SIZE = 1024;
	constexpr u32 MAX_SUPERSAMPLE = 4; // --supersample: 4 x 4 samples per pixel

	struct FormatOptions
	{
		const char* m_Caps = nullptr;
		bool m_PrintCapabilities = false;
		const char* m_PreviewPath = nullptr;
		const char* m_GoldenPath = nullptr;
		const char* m_ViewerModel = nullptr; // grid or a glTF path
		u32 m_ParticleCount = 0; // --particles N: a GPU particle fountain in the stress scene
		// --models a.glb,b.glb: the stress scene made of these models (showcase)
		const char* m_Models = nullptr;
		bool m_WasMeshesSpecified = false;
		// --env: "studio" (the bundled Assets/studio.exr), "sky" or a .hdr / .exr file
		const char* m_Environment = "studio";
		bool m_HasEnvironment = false; // --env was given: the stress scene is lit by it
		// --no-env: the textured showcase (--models) is not lit by the studio environment it gets by default
		bool m_IsEnvironmentOff = false;
		// the environment is the showcase's default (no --env was given): failing to use it falls back to the directional light
		bool m_IsEnvironmentDefault = false;
		// --no-tint: every copy keeps the model's own colours (one tint variant)
		bool m_IsTintOff = false;
		const char* m_ViewerStudioGoldenPath = nullptr; // --viewer-studio-golden
		// --bloom on|off (the golden runs of the material-feature scenes keep it off)
		bool m_IsBloomEnabled = true;
		// --hdr-format auto|rgba16f|rg11b10f: the viewer's HDR target (ModelViewer.h ChooseViewerHDRFormat), for A/B runs
		// on a phone
		render::ViewerHDRFormat m_HdrFormat = render::ViewerHDRFormat::AUTO;
		f32 m_BloomIntensity = -1.0f; // --bloom-intensity; negative = the viewer's default
		f32 m_Exposure = 1.0f; // --exposure
		// --distance-scale: below 1 moves the camera closer than the fit to the whole model
		f32 m_DistanceScale = 1.0f;
		// --ibl-bench: bake the environment serially and on the job system, compare the bytes
		bool m_IsIBLBenchmark = false;
		// where "studio" is looked for first ("" = the current directory)
		std::string m_EnvironmentSearchDirectory;
		// --ibl-size: edge of the specular cube's mip 0 (0 = the showcase default, 256)
		u32 m_IBLSize = 0;
		// --turntable: write one orbit of frames here instead of one screenshot
		const char* m_TurntableDirectory = nullptr;
		// --material-variants: tint variants of the stress scene's materials (0 = the scene's default)
		u32 m_MaterialVariants = 0;
		// --background-size: edge of the backdrop cube (0 = no separate backdrop)
		u32 m_BackgroundSize = SHOWCASE_BACKGROUND_CUBE_SIZE;
		// --background-peak: brightest backdrop radiance (0 = no limit)
		f32 m_BackgroundPeak = 0.0f;
		f32 m_EnvironmentYaw = 0.0f; // --env-yaw: radians the environment is turned around +Y
		const char* m_ViewerGoldenPath = nullptr;
		const char* m_ViewerLightsGoldenPath = nullptr;
		const char* m_ViewerAlphaGoldenPath = nullptr;
		const char* m_ViewerCoatGoldenPath = nullptr;
		std::string m_Light = "model"; // --light
		bool m_IsShadowEnabled = true; // --shadow on|off
		u32 m_ShadowSize = render::DEFAULT_SHADOW_RESOLUTION; // --shadow-size
		u32 m_LodCount = 0; // --lods N: simplified levels per primitive of an imported model
		// --tangents on|off: MikkTSpace tangents (off = the shader derives the frame)
		bool m_AreTangentsGenerated = true;
		const char* m_ViewerNormalGoldenPath = nullptr;
		// --sun-scale: the sun light is this many times the illuminance that matches the sky
		f32 m_SunScale = 1.0f;
		f32 m_Yaw = 0.6f;
		f32 m_Pitch = 0.25f;
		bool m_ShouldWriteGolden = false;
		const char* m_Scene = nullptr;
		const char* m_ScreenshotPath = nullptr;
		// --renderdoc-capture: the file path prefix of the capture, null without the option
		const char* m_RenderDocCapturePath = nullptr;
		// the capture state of this run (opened by RunTool before any device exists), null without --renderdoc-capture
		render::RenderDocCapture* m_RenderDoc = nullptr;
		const char* m_Backend = nullptr;
		u32 m_DisabledTiers = 0; // --disable-tier
		u32 m_FrameSlotCount = 0; // --frame-slots
		const char* m_ShaderDirectory = nullptr;
		std::string m_Shape = "sphere";
		u32 m_Size = 256;
		u32 m_InstanceCount = 10000;
		// --instances was given (the viewer benchmark keeps the model's own otherwise)
		bool m_HasInstanceCount = false;
		// --instances was not a number from 0 to MAX_INSTANCE_COUNT
		bool m_HasBadInstanceCount = false;
		u32 m_MeshCount = 0;
		u32 m_FrameCount = 60;
		u32 m_Width = 1280;
		u32 m_Height = 720;
		// --size gave a width and a height that differ (the default above does not count)
		bool m_HasRectangularSize = false;
		f32 m_AnimatePercent = 0.0f;
		bool m_IsBenchmark = false;
		// --supersample: the stress scene renders at this multiple of the size
		u32 m_Supersample = 1;
		// --cull cpu|gpu|auto; auto (the default) follows the device's GPU culling probe (ChooseCullMode)
		std::string m_CullMode = "auto";
		// --occlusion on|off: two-phase Hi-Z occlusion culling (needs the GPU culling path)
		bool m_IsOcclusionOn = false;
		// An unknown option, or one without its value: a usage error (exit code 2)
		bool m_HasUnknownOption = false;
		// --frame-graph: print the frame graph plan of the last frame
		bool m_PrintFrameGraph = false;
		// --packed-instances on|off: the 32-byte instance record (Renderer.h)
		bool m_UsesPackedInstances = false;
		// --msaa 1|2|4|8: samples per pixel of --preview and --scene stress (the device may give fewer; golden checks keep 1).
		// One by default, so stress benchmarks and preview pictures stay comparable between runs;
		// the editor's views ask for DEFAULT_VIEW_SAMPLE_COUNT.
		u32 m_SampleCount = render::SINGLE_SAMPLE;
		render::MaterialRecord m_Material;
	};

	// True when `name` is a shape name; `shape` is then that shape.
	bool FindShape(const std::string& name, render::MeshShape& shape)
	{
		for (u32 i = 0; i < render::MESH_SHAPE_COUNT; ++i)
		{
			if (name == render::MeshShapeName(static_cast<render::MeshShape>(i)))
			{
				shape = static_cast<render::MeshShape>(i);

				return true;
			}
		}

		return false;
	}

	render::MeshShape ParseShape(const std::string& name)
	{
		render::MeshShape shape = render::MeshShape::SPHERE;
		FindShape(name, shape); // an unknown name was refused when the option was read (--shape)

		return shape;
	}

	// A whole number from 0 to `maximum` (no sign, no trailing text). False for anything else, which leaves `count`.
	bool ParseBoundedCount(const char* text, u32 maximum, u32& count)
	{
		// strtoll also takes leading spaces and a sign: refuse them here so the value is digits only
		const bool startsWithDigit = text[0] >= '0' && text[0] <= '9';
		char* end = nullptr;
		const long long value = std::strtoll(text, &end, 10);

		if (!startsWithDigit || *end != 0 || value > static_cast<long long>(maximum))
		{
			return false;
		}

		count = static_cast<u32>(value);

		return true;
	}

	// A finite number and nothing after it. False for anything else, which leaves `number`.
	bool ParseFiniteNumber(const char* text, f32& number)
	{
		char* end = nullptr;
		const f32 value = std::strtof(text, &end);
		const bool isWholeText = end != text && *end == 0;
		const bool isValueFinite = std::isfinite(value);

		if (!isWholeText || !isValueFinite)
		{
			return false;
		}

		number = value;

		return true;
	}

	// The value of --color: three numbers "r,g,b". False for anything else, which leaves `color`.
	bool ParseColor(const char* text, f32 (&color)[3])
	{
		constexpr u32 CHANNEL_COUNT = 3;
		const std::string channels = text;
		f32 parsed[CHANNEL_COUNT] = {};
		size_t begin = 0;

		for (u32 channel = 0; channel < CHANNEL_COUNT; ++channel)
		{
			const bool isLast = channel + 1 == CHANNEL_COUNT;
			const size_t end = isLast ? channels.size() : channels.find(',', begin);

			if (end == std::string::npos)
			{
				return false;
			}

			const std::string channelText = channels.substr(begin, end - begin);

			if (!ParseFiniteNumber(channelText.c_str(), parsed[channel]))
			{
				return false;
			}

			begin = end + 1;
		}

		std::copy_n(parsed, CHANNEL_COUNT, color);

		return true;
	}

	// The value of --instances: a whole number from 0 to MAX_INSTANCE_COUNT. False for anything else, which leaves `count`.
	bool ParseInstanceCount(const char* text, u32& count)
	{
		return ParseBoundedCount(text, MAX_INSTANCE_COUNT, count);
	}

	// The value of --size: "N" (a square) or "WxH", each side from 1 to MAX_SIZE_OPTION. False for anything else, which leaves
	// both.
	bool ParseSizeOption(const char* text, u32& width, u32& height)
	{
		const char* separator = std::strchr(text, 'x');
		const std::string widthText = separator != nullptr ? std::string(text, separator) : std::string(text);
		u32 parsedWidth = 0;
		u32 parsedHeight = 0;

		if (!ParseBoundedCount(widthText.c_str(), MAX_SIZE_OPTION, parsedWidth))
		{
			return false;
		}

		const bool isSquare = separator == nullptr;
		bool hasHeight = true;

		if (!isSquare)
		{
			hasHeight = ParseBoundedCount(separator + 1, MAX_SIZE_OPTION, parsedHeight);
		}

		if (!hasHeight || parsedWidth == 0 || (!isSquare && parsedHeight == 0))
		{
			return false;
		}

		width = parsedWidth;
		height = isSquare ? parsedWidth : parsedHeight;

		return true;
	}

	// The options only the GPU stress path reads: the CPU benchmark (--scene stress --bench without --screenshot) opens no device
	// and rejects them instead of dropping them.
	const char* const GPU_ONLY_STRESS_OPTIONS[] =
	{
		"--backend",
		"--cull",
		"--occlusion",
		"--packed-instances",
		"--frame-graph",
		"--particles",
		"--models",
		"--supersample",
		"--frame-slots",
		"--disable-tier",
		"--msaa",
		"--renderdoc-capture",
	};

	// The entry of GPU_ONLY_STRESS_OPTIONS that `argument` equals, or null.
	const char* FindGPUOnlyStressOption(const char* argument)
	{
		for (const char* name : GPU_ONLY_STRESS_OPTIONS)
		{
			if (std::strcmp(argument, name) == 0)
			{
				return name;
			}
		}

		return nullptr;
	}

	// The first GPU-only stress option on the command line, or null.
	const char* FirstGPUOnlyStressOption(int argc, char** argv)
	{
		for (int i = 1; i < argc; ++i)
		{
			const char* name = FindGPUOnlyStressOption(argv[i]);

			if (name != nullptr)
			{
				return name;
			}
		}

		return nullptr;
	}

	// An unknown option, or one without its value: reported here, and the run ends with exit code 2 (RunTool).
	void ReportUnknownOption(FormatOptions& options, const std::string& arg)
	{
		std::fprintf(stderr, "prismlab_render: unknown or incomplete option %s\n", arg.c_str());
		options.m_HasUnknownOption = true;
	}

	// A value an option does not take: reported here, and the run ends with exit code 2 like an unknown option.
	void ReportBadValue(FormatOptions& options, const std::string& arg, const char* value, const char* expected)
	{
		std::fprintf(stderr, "prismlab_render: %s %s: expected %s\n", arg.c_str(), value, expected);
		options.m_HasUnknownOption = true;
	}

	// True when every name of a comma separated list is one that `isKnown` accepts; empty entries are allowed.
	template <typename Predicate>
	bool AreListedNamesKnown(const char* list, const Predicate& isKnown)
	{
		const std::string names = list;
		size_t begin = 0;

		while (begin <= names.size())
		{
			const size_t comma = names.find(',', begin);
			const size_t end = comma == std::string::npos ? names.size() : comma;
			const std::string name = names.substr(begin, end - begin);
			const bool hasName = !name.empty();
			const bool isNameKnown = isKnown(name);

			if (hasName && !isNameKnown)
			{
				return false;
			}

			begin = end + 1;
		}

		return true;
	}

	bool IsLightName(const std::string& name)
	{
		return name == "model" || name == "none" || name == "sun" || name == "point" || name == "spot";
	}

	bool IsTierName(const std::string& name)
	{
		const u32 tierBit = render::ParseTierName(name.c_str());

		return name == "all" || tierBit != 0;
	}

	bool IsBackendName(const std::string& name)
	{
		return name == "vulkan" || name == "direct3d12" || name == "sdlgpu-vulkan" || name == "sdlgpu";
	}

	// The value of an on|off option: false (with `isOn` unchanged) for anything else.
	bool ParseOnOff(const char* text, bool& isOn)
	{
		const bool isOnText = std::strcmp(text, "on") == 0;

		if (isOnText)
		{
			isOn = true;

			return true;
		}

		const bool isOffText = std::strcmp(text, "off") == 0;

		if (isOffText)
		{
			isOn = false;

			return true;
		}

		return false;
	}

	// --cull cpu|gpu|auto, --occlusion on|off, --packed-instances on|off: a value outside its list is a usage error.
	void ParseStressPathOption(FormatOptions& options, const std::string& arg, const char* value)
	{
		const std::string_view text = value;

		if (arg == "--cull")
		{
			options.m_CullMode = value;

			if (text != "cpu" && text != "gpu" && text != "auto")
			{
				ReportBadValue(options, arg, value, "cpu, gpu or auto");
			}

			return;
		}

		bool& isOn = arg == "--occlusion" ? options.m_IsOcclusionOn : options.m_UsesPackedInstances;

		if (!ParseOnOff(value, isOn))
		{
			ReportBadValue(options, arg, value, "on or off");
		}
	}

	// The options that take no value.
	bool ParseFlagOption(FormatOptions& options, const std::string& arg)
	{
		if (arg == "--caps")
		{
			options.m_PrintCapabilities = true;
		}
		else if (arg == "--ibl-bench")
		{
			options.m_IsIBLBenchmark = true;
		}
		else if (arg == "--write")
		{
			options.m_ShouldWriteGolden = true;
		}
		else if (arg == "--frame-graph")
		{
			options.m_PrintFrameGraph = true;
		}
		else if (arg == "--bench")
		{
			options.m_IsBenchmark = true;
		}
		else if (arg == "--no-env")
		{
			options.m_IsEnvironmentOff = true;
		}
		else if (arg == "--no-tint")
		{
			options.m_IsTintOff = true;
		}
		else
		{
			return false;
		}

		return true;
	}

	// The options that name a golden image to compare with (or write).
	bool ParseGoldenPathOption(FormatOptions& options, const std::string& arg, const char* value)
	{
		if (arg == "--golden-check")
		{
			options.m_GoldenPath = value;
		}
		else if (arg == "--viewer-golden")
		{
			options.m_ViewerGoldenPath = value;
		}
		else if (arg == "--viewer-studio-golden")
		{
			options.m_ViewerStudioGoldenPath = value;
		}
		else if (arg == "--viewer-lights-golden")
		{
			options.m_ViewerLightsGoldenPath = value;
		}
		else if (arg == "--viewer-alpha-golden")
		{
			options.m_ViewerAlphaGoldenPath = value;
		}
		else if (arg == "--viewer-coat-golden")
		{
			options.m_ViewerCoatGoldenPath = value;
		}
		else if (arg == "--viewer-normal-golden")
		{
			options.m_ViewerNormalGoldenPath = value;
		}
		else
		{
			return false;
		}

		return true;
	}

	// The options whose value is text: a path, a name or a mode.
	bool ParseStringOption(FormatOptions& options, const std::string& arg, const char* value)
	{
		if (arg == "--preview")
		{
			options.m_PreviewPath = value;
		}
		else if (arg == "--models")
		{
			options.m_Models = value;
		}
		else if (arg == "--viewer")
		{
			options.m_ViewerModel = value;
		}
		else if (arg == "--turntable")
		{
			options.m_TurntableDirectory = value;
		}
		else if (arg == "--light")
		{
			options.m_Light = value;
			const bool areLightsKnown = AreListedNamesKnown(value, IsLightName);

			if (!areLightsKnown)
			{
				ReportBadValue(options, arg, value, "model, none, sun, point or spot, separated by commas");
			}
		}
		else if (arg == "--env")
		{
			options.m_Environment = value;
			options.m_HasEnvironment = true;
		}
		else if (arg == "--scene")
		{
			options.m_Scene = value;
		}
		else if (arg == "--screenshot")
		{
			options.m_ScreenshotPath = value;
		}
		else if (arg == "--renderdoc-capture")
		{
			options.m_RenderDocCapturePath = value;
		}
		else if (arg == "--backend")
		{
			options.m_Backend = value;
			const bool isBackendKnown = IsBackendName(value);

			if (!isBackendKnown)
			{
				ReportBadValue(options, arg, value, "vulkan, direct3d12, sdlgpu-vulkan or sdlgpu");
			}
		}
		else if (arg == "--stdout-file")
		{
			// handled in main()
		}
		else if (arg == "--actual-dir")
		{
			g_ActualDirectory = value;
		}
		else if (arg == "--shaders")
		{
			options.m_ShaderDirectory = value;
		}
		else if (arg == "--shape")
		{
			options.m_Shape = value;
			render::MeshShape shape = render::MeshShape::SPHERE;

			if (!FindShape(options.m_Shape, shape))
			{
				ReportBadValue(options, arg, value, "cube, sphere, torus, cylinder or plane");
			}
		}
		else
		{
			return false;
		}

		return true;
	}

	// Stores the value of a count option, or reports it (exit code 2) when it is not a whole number from 0 to `maximum`: a
	// typo such as --ibl-size -1 is a usage error, not four billion texels.
	void SetCountOption(FormatOptions& options, const std::string& arg, const char* value, u32 maximum, u32& count)
	{
		if (!ParseBoundedCount(value, maximum, count))
		{
			char expected[64];
			std::snprintf(expected, sizeof expected, "a whole number from 0 to %u", maximum);
			ReportBadValue(options, arg, value, expected);
		}
	}

	// Stores the value of a number option, or reports it (exit code 2) when it is not a number: "--exposure bright" is a usage
	// error, not an exposure of 0.
	void SetNumberOption(FormatOptions& options, const std::string& arg, const char* value, f32& number)
	{
		if (!ParseFiniteNumber(value, number))
		{
			ReportBadValue(options, arg, value, "a number");
		}
	}

	// The options whose value is a count or a size.
	bool ParseCountOption(FormatOptions& options, const std::string& arg, const char* value)
	{
		if (arg == "--particles")
		{
			SetCountOption(options, arg, value, MAX_COUNT_OPTION, options.m_ParticleCount);
		}
		else if (arg == "--meshes")
		{
			SetCountOption(options, arg, value, MAX_COUNT_OPTION, options.m_MeshCount);
			options.m_WasMeshesSpecified = true;
		}
		else if (arg == "--material-variants")
		{
			SetCountOption(options, arg, value, MAX_COUNT_OPTION, options.m_MaterialVariants);
		}
		else if (arg == "--background-size")
		{
			SetCountOption(options, arg, value, MAX_SIZE_OPTION, options.m_BackgroundSize);
		}
		else if (arg == "--ibl-size")
		{
			SetCountOption(options, arg, value, MAX_SIZE_OPTION, options.m_IBLSize);
		}
		else if (arg == "--lods")
		{
			SetCountOption(options, arg, value, MAX_LOD_COUNT_OPTION, options.m_LodCount);
		}
		else if (arg == "--shadow-size")
		{
			SetCountOption(options, arg, value, MAX_SIZE_OPTION, options.m_ShadowSize);
		}
		else if (arg == "--frame-slots")
		{
			SetCountOption(options, arg, value, render::FRAME_SLOT_COUNT, options.m_FrameSlotCount);
		}
		else if (arg == "--disable-tier")
		{
			const bool areTiersKnown = AreListedNamesKnown(value, IsTierName);

			if (areTiersKnown)
			{
				options.m_DisabledTiers |= render::ParseTierList(value);
			}
			else
			{
				ReportBadValue(options, arg, value, "names of device tiers (--caps lists them) or all, separated by commas");
			}
		}
		else if (arg == "--size")
		{
			if (ParseSizeOption(value, options.m_Width, options.m_Height))
			{
				options.m_Size = options.m_Width;
				options.m_HasRectangularSize = options.m_Width != options.m_Height;
			}
			else
			{
				char expected[64];
				std::snprintf(expected, sizeof expected, "N or WxH, each from 1 to %u", MAX_SIZE_OPTION);
				ReportBadValue(options, arg, value, expected);
			}
		}
		else if (arg == "--instances")
		{
			options.m_HasBadInstanceCount |= !ParseInstanceCount(value, options.m_InstanceCount);

			options.m_HasInstanceCount = true;
		}
		else if (arg == "--frames")
		{
			SetCountOption(options, arg, value, MAX_COUNT_OPTION, options.m_FrameCount);
			options.m_FrameCount = std::max(options.m_FrameCount, 1u);
		}
		else if (arg == "--supersample")
		{
			SetCountOption(options, arg, value, MAX_SUPERSAMPLE, options.m_Supersample);
			options.m_Supersample = std::max(options.m_Supersample, 1u);
		}
		else
		{
			return false;
		}

		return true;
	}

	// --hdr-format auto|rgba16f|rg11b10f: the viewer's HDR target for A/B runs.
	void ParseHDRFormatOption(FormatOptions& options, const std::string& arg, const char* value)
	{
		const std::string_view text = value;

		if (text == "auto")
		{
			options.m_HdrFormat = render::ViewerHDRFormat::AUTO;
		}
		else if (text == "rgba16f")
		{
			options.m_HdrFormat = render::ViewerHDRFormat::RGBA16F;
		}
		else if (text == "rg11b10f")
		{
			options.m_HdrFormat = render::ViewerHDRFormat::RG11B10F;
		}
		else
		{
			ReportBadValue(options, arg, value, "auto, rgba16f or rg11b10f");
		}
	}

	// The options whose value is a number, a colour or an on|off switch.
	bool ParseNumberOption(FormatOptions& options, const std::string& arg, const char* value)
	{
		if (arg == "--bloom")
		{
			// on|off only, like --cull and --occlusion: another text is a usage error, not "on"
			if (!ParseOnOff(value, options.m_IsBloomEnabled))
			{
				ReportBadValue(options, arg, value, "on or off");
			}
		}
		else if (arg == "--hdr-format")
		{
			ParseHDRFormatOption(options, arg, value);
		}
		else if (arg == "--bloom-intensity")
		{
			SetNumberOption(options, arg, value, options.m_BloomIntensity);
		}
		else if (arg == "--distance-scale")
		{
			SetNumberOption(options, arg, value, options.m_DistanceScale);
		}
		else if (arg == "--exposure")
		{
			SetNumberOption(options, arg, value, options.m_Exposure);
		}
		else if (arg == "--env-yaw")
		{
			SetNumberOption(options, arg, value, options.m_EnvironmentYaw);
		}
		else if (arg == "--background-peak")
		{
			SetNumberOption(options, arg, value, options.m_BackgroundPeak);
		}
		else if (arg == "--shadow")
		{
			if (!ParseOnOff(value, options.m_IsShadowEnabled))
			{
				ReportBadValue(options, arg, value, "on or off");
			}
		}
		else if (arg == "--sun-scale")
		{
			SetNumberOption(options, arg, value, options.m_SunScale);
		}
		else if (arg == "--tangents")
		{
			if (!ParseOnOff(value, options.m_AreTangentsGenerated))
			{
				ReportBadValue(options, arg, value, "on or off");
			}
		}
		else if (arg == "--yaw")
		{
			SetNumberOption(options, arg, value, options.m_Yaw);
		}
		else if (arg == "--pitch")
		{
			SetNumberOption(options, arg, value, options.m_Pitch);
		}
		else if (arg == "--animate")
		{
			SetNumberOption(options, arg, value, options.m_AnimatePercent);
		}
		else if (arg == "--color")
		{
			if (!ParseColor(value, options.m_Material.m_BaseColor))
			{
				ReportBadValue(options, arg, value, "three numbers r,g,b");
			}
		}
		else if (arg == "--metallic")
		{
			SetNumberOption(options, arg, value, options.m_Material.m_Metallic);
		}
		else if (arg == "--roughness")
		{
			SetNumberOption(options, arg, value, options.m_Material.m_Roughness);
		}
		else if (arg == "--cull" || arg == "--occlusion" || arg == "--packed-instances")
		{
			ParseStressPathOption(options, arg, value);
		}
		else
		{
			return false;
		}

		return true;
	}

	// --msaa 1|2|4|8: any other value is a usage error. False when `arg` is not --msaa.
	bool ParseSampleCountOption(FormatOptions& options, const std::string& arg, const char* value)
	{
		if (arg != "--msaa")
		{
			return false;
		}

		if (!render::ParseSampleCount(value, options.m_SampleCount))
		{
			ReportBadValue(options, arg, value, "1, 2, 4 or 8");
		}

		return true;
	}

	// The option `arg` with its `value`: false when `arg` is not an option that takes one.
	bool ParseValueOption(FormatOptions& options, const std::string& arg, const char* value)
	{
		const bool isSampleCount = ParseSampleCountOption(options, arg, value);

		if (isSampleCount)
		{
			return true;
		}

		const bool isGoldenPath = ParseGoldenPathOption(options, arg, value);

		if (isGoldenPath)
		{
			return true;
		}

		const bool isString = ParseStringOption(options, arg, value);

		if (isString)
		{
			return true;
		}

		const bool isCount = ParseCountOption(options, arg, value);

		if (isCount)
		{
			return true;
		}

		const bool isNumber = ParseNumberOption(options, arg, value);

		return isNumber;
	}

	// True when --scene names the stress scene.
	bool IsStressSceneRequested(const FormatOptions& options)
	{
		if (options.m_Scene == nullptr)
		{
			return false;
		}

		return std::strcmp(options.m_Scene, "stress") == 0;
	}

	// True when argument `index` is followed by an argument that is not itself an option.
	bool HasOptionValue(int argc, char** argv, int index)
	{
		if (index + 1 >= argc)
		{
			return false;
		}

		return std::strncmp(argv[index + 1], "--", 2) != 0;
	}

	FormatOptions ParseOptions(int argc, char** argv)
	{
		FormatOptions options;

		for (int i = 1; i < argc; ++i)
		{
			const std::string arg = argv[i];
			// An option's value is the next argument unless that is an option itself: "--frames --caps" lacks the frame count and
			// must not swallow --caps, so --frames is incomplete (a usage error).
			const bool hasValue = HasOptionValue(argc, argv, i);

			if (ParseFlagOption(options, arg))
			{
				continue;
			}

			bool isValueParsed = false;

			if (hasValue)
			{
				isValueParsed = ParseValueOption(options, arg, argv[i + 1]);
			}

			if (isValueParsed)
			{
				i += 1; // the value; clang rejects ++ here, the loop header already steps
			}
			else
			{
				ReportUnknownOption(options, arg);
			}
		}

		return options;
	}

	bool LoadPNG(const char* path, std::vector<u8>& rgba, u32& width, u32& height)
	{
		SDL_Surface* loaded = SDL_LoadPNG(path);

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
			std::fprintf(stderr, "prismlab_render: RenderDoc wrote no capture of the frame\n");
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

	// False, with the reason printed, when the device cannot draw into a picture of this side.
	bool CheckPictureSide(const render::Device& device, u32 side)
	{
		const u32 maxSide = device.m_Capabilities.m_MaxTextureSide;

		if (side <= maxSide)
		{
			return true;
		}

		std::printf("FAIL: a picture of %u pixels a side is larger than this GPU draws (%u)\n", side, maxSide);

		return false;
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

	int RunPreview(const FormatOptions& options, const char* outputPath)
	{
		render::Device device;
		render::ShaderBlobs blobs;

		if (const int code = OpenDeviceAndShaders(options, device, blobs))
		{
			return code;
		}

		jobs::JobSystem jobSystem(TOOL_WORKER_COUNT);
		render::MaterialPreview preview;

		const bool isCreated = render::CreateMaterialPreview
		(
			preview,
			device,
			blobs,
			options.m_Size,
			{ .m_Jobs = &jobSystem },
			options.m_SampleCount
		);

		if (!isCreated)
		{
			render::DestroyDevice(device);

			return 1;
		}

		render::SetPreviewShape(preview, ParseShape(options.m_Shape));
		render::SetMaterial(preview.m_Materials, preview.m_Material, options.m_Material);
		render::SetPreviewYaw(preview, GOLDEN_YAW);
		std::vector<u8> rgba;
		bool ok = render::RenderPreview(preview, rgba);

		if (ok)
		{
			ok = render::gputest::SavePNG(outputPath, rgba, options.m_Size, options.m_Size);
		}

		if (ok)
		{
			ok = IsDeviceRunClean(device);
		}

		if (options.m_PrintFrameGraph)
		{
			std::printf("%s", render::DescribeFrameGraph(preview.m_Renderer.m_FrameGraph).c_str());
		}

		std::printf("preview %s on %s: %s\n", outputPath, render::GetBackendName(device), ok ? "ok" : "FAILED");

		render::DestroyMaterialPreview(preview);
		render::DestroyDevice(device);

		return ok ? 0 : 1;
	}

	// The image the golden test renders: a fixed material on a sphere.
	bool RenderGolden(
		render::Device& device,
		const render::ShaderBlobs& blobs,
		std::vector<u8>& rgba,
		render::FrameStats& stats
	)
	{
		jobs::JobSystem jobSystem(TOOL_WORKER_COUNT);
		render::MaterialPreview preview;

		const bool isCreated =
			render::CreateMaterialPreview(preview, device, blobs, GOLDEN_SIZE, { .m_Jobs = &jobSystem }, GOLDEN_SAMPLE_COUNT);

		if (!isCreated)
		{
			return false;
		}

		render::MaterialRecord material;
		material.m_BaseColor[0] = 0.85f;
		material.m_BaseColor[1] = 0.35f;
		material.m_BaseColor[2] = 0.2f;
		material.m_Metallic = 0.2f;
		material.m_Roughness = 0.35f;
		render::SetPreviewShape(preview, render::MeshShape::SPHERE);
		render::SetMaterial(preview.m_Materials, preview.m_Material, material);
		render::SetPreviewYaw(preview, GOLDEN_YAW);
		const bool ok = render::RenderPreview(preview, rgba);
		stats = preview.m_Stats;
		render::DestroyMaterialPreview(preview);

		return ok;
	}

	// Compares `image` (size x size RGBA8) with the stored golden, or writes it when `write`. Prints the verdict; 0 = pass.
	int CompareWithGolden(
		const std::vector<u8>& image,
		u32 size,
		const char* goldenPath,
		bool shouldWrite,
		const std::string& backend
	)
	{
		if (shouldWrite)
		{
			const bool ok = render::gputest::SavePNG(goldenPath, image, size, size);
			std::printf("golden %s %s from %s\n", ok ? "written to" : "NOT written to", goldenPath, backend.c_str());

			return ok ? 0 : 1;
		}

		std::vector<u8> golden;
		u32 width = 0;
		u32 height = 0;

		const bool isGoldenLoaded = LoadPNG(goldenPath, golden, width, height);

		if (!isGoldenLoaded || width != size || height != size)
		{
			std::printf("FAIL: golden image %s missing or not %ux%u\n", goldenPath, size, size);

			return 1;
		}

		const render::gputest::PictureDifference difference =
			render::gputest::ComparePictures(image, golden, GOLDEN_BAD_PIXEL_DIFFERENCE);

		const f64 mean = difference.m_Mean;
		const f64 badFraction = difference.m_BadFraction;
		const u32 maxDifference = difference.m_MaxDifference;

		if (!g_ActualDirectory.empty())
		{
			// the name without its folder and whatever extension it has (none, or not four characters, included)
			const std::string goldenStem = std::filesystem::path(goldenPath).stem().string();
			const std::string actualPath = g_ActualDirectory + "/" + goldenStem + "." + backend + ".png";
			const bool isSaved = render::gputest::SavePNG(actualPath.c_str(), image, size, size);
			std::printf("rendered image %s %s\n", isSaved ? "saved to" : "NOT saved to", actualPath.c_str());

			if (!isSaved)
			{
				return 1;
			}
		}

		const bool ok = mean <= GOLDEN_MAX_MEAN_ERROR && badFraction <= GOLDEN_MAX_BAD_FRACTION;
		std::printf
		(
			"golden %s on %s: mean error %.3f (max %.1f), off pixels %.3f %% (max %.1f %%), worst channel difference %u -> "
			"%s\n",
			goldenPath,
			backend.c_str(),
			mean,
			GOLDEN_MAX_MEAN_ERROR,
			badFraction * 100.0,
			GOLDEN_MAX_BAD_FRACTION * 100.0,
			maxDifference,
			ok ? "PASS" : "FAIL"
		);

		if (!ok)
		{
			char actualImagePath[600];
			std::snprintf(actualImagePath, sizeof actualImagePath, "%s.actual-%s.png", goldenPath, backend.c_str());

			const bool isActualSaved = render::gputest::SavePNG(actualImagePath, image, size, size);
			std::printf("actual image %s %s\n", isActualSaved ? "written to" : "NOT written to", actualImagePath);
		}

		return ok ? 0 : 1;
	}

	int RunGoldenCheck(const FormatOptions& options)
	{
		render::Device device;
		render::ShaderBlobs blobs;

		if (const int code = OpenDeviceAndShaders(options, device, blobs))
		{
			return code;
		}

		std::vector<u8> image;
		render::FrameStats planStats;

		if (!RenderGolden(device, blobs, image, planStats))
		{
			render::DestroyDevice(device);

			return 1;
		}

		// The frame graph's plan for this frame: the preview is one render pass, and the only attachment traffic is
		// storing the colour target; the depth stays in tile memory.
		constexpr u32 EXPECTED_RENDER_PASSES = 1;
		constexpr u64 EXPECTED_ATTACHMENT_BYTES = static_cast<u64>(GOLDEN_SIZE) * GOLDEN_SIZE * 4;
		const bool planOk =
			planStats.m_RenderPasses == EXPECTED_RENDER_PASSES &&
			planStats.m_AttachmentBytes == EXPECTED_ATTACHMENT_BYTES;
		std::printf
		(
			"frame graph: %u render pass(es), %llu attachment bytes (expected %u, %llu) -> %s\n",
			planStats.m_RenderPasses,
			static_cast<unsigned long long>(planStats.m_AttachmentBytes),
			EXPECTED_RENDER_PASSES,
			static_cast<unsigned long long>(EXPECTED_ATTACHMENT_BYTES),
			planOk ? "ok" : "FAIL"
		);

		bool isRunFailed = !planOk;

		if (!isRunFailed)
		{
			isRunFailed = !IsDeviceRunClean(device);
		}

		if (isRunFailed)
		{
			render::DestroyDevice(device);

			return 1;
		}

		const std::string backend = render::GetBackendName(device);
		render::DestroyDevice(device);

		return CompareWithGolden(image, GOLDEN_SIZE, options.m_GoldenPath, options.m_ShouldWriteGolden, backend);
	}

	// ------------------------------------------------------------------------------------------------ PBR model viewer
	constexpr u32 VIEWER_GOLDEN_SIZE = 256;
	constexpr u32 VIEWER_GRID_COLUMNS = 7;
	constexpr u32 VIEWER_GRID_ROWS = 5;
	const render::IBLDesc VIEWER_IBL =
	{
		.m_SpecularSize = 128,
		.m_SpecularMipCount = 6,
		.m_SpecularSampleCount = 96,
		.m_LutSize = 64,
		.m_BrdfLutSampleCount = 128,
	};

	// the source cube made from an equirectangular image for the showcase bake
	constexpr u32 STUDIO_CUBE_SIZE = 256;
	constexpr u32 GOLDEN_CUBE_SIZE = 128; // the source cube size of the golden runs
	constexpr u32 SKY_CUBE_SIZE = 256;
	// Most specular mip levels a showcase bake of --ibl-size gets (a 2048 texel face has 12).
	constexpr u32 MAX_SHOWCASE_SPECULAR_MIPS = 12;

	// The environment named on the command line as an equirectangular source cube: "sky", "studio" (Assets/studio.exr, the sky when
	// the file is not found) or a Radiance .hdr / OpenEXR file.
	bool BuildEnvironmentCube(
		const char* name,
		const char* searchDirectory,
		u32 imageCubeSize,
		render::EnvironmentCube& cube,
		std::string& described,
		bool isSmooth = false
	)
	{
		std::string path = name;

		if (std::strcmp(name, "studio") == 0)
		{
			if (!render::FindStudioEnvironment(path, searchDirectory))
			{
				std::fprintf
				(
					stderr,
					"prismlab_render: %.*s not found from the current directory up; using the procedural sky\n",
					static_cast<int>(render::STUDIO_ENVIRONMENT_PATHS[0].size()),
					render::STUDIO_ENVIRONMENT_PATHS[0].data()
				);

				name = "sky";
			}
		}

		if (std::strcmp(name, "sky") == 0)
		{
			render::RenderSkyToCube({}, SKY_CUBE_SIZE, cube);
			described = "sky";

			return true;
		}

		described = path;

		return render::LoadEnvironmentCube(path.c_str(), 0.0f, imageCubeSize, cube, isSmooth);
	}

	// The environment as lighting data. `isShowcase` bakes the larger IBL (MakeShowcaseIBLDesc, `iblSize` overrides its edge) from a
	// larger source cube; the golden runs keep VIEWER_IBL and their small cube so their stored pictures stay comparable. Prints what it
	// built and how long the bake took on `jobSystem`.
	bool BuildEnvironment(
		const char* name,
		const char* searchDirectory,
		bool isShowcase,
		u32 iblSize,
		u32 backgroundSize,
		jobs::JobSystem& jobSystem,
		render::BakedIBL& ibl
	)
	{
		render::EnvironmentCube cube;
		std::string described;

		// Mip 0 of the specular cube takes one source texel each, so the source has its size.
		const u32 showcaseCubeSize = iblSize != 0 ? iblSize : STUDIO_CUBE_SIZE;

		if (!BuildEnvironmentCube(name, searchDirectory, isShowcase ? showcaseCubeSize : GOLDEN_CUBE_SIZE, cube, described))
		{
			return false;
		}

		render::IBLDesc desc = isShowcase ? render::MakeShowcaseIBLDesc() : VIEWER_IBL;

		if (isShowcase && iblSize != 0)
		{
			desc.m_SpecularSize = iblSize;
			desc.m_SpecularMipCount = 1;

			while ((iblSize >> desc.m_SpecularMipCount) >= 1 && desc.m_SpecularMipCount < MAX_SHOWCASE_SPECULAR_MIPS)
			{
				++desc.m_SpecularMipCount;
			}
		}

		const auto start = std::chrono::steady_clock::now();
		render::BuildIBL(cube, desc, ibl, &jobSystem);

		if (isShowcase && backgroundSize != 0)
		{
			render::EnvironmentCube backdrop;
			std::string backdropDescribed;

			if (BuildEnvironmentCube(name, searchDirectory, backgroundSize, backdrop, backdropDescribed, true))
			{
				ibl.m_BackgroundSize = backdrop.m_Size;
				ibl.m_Background = std::move(backdrop.m_Rgba);
			}
			else
			{
				// the viewer then draws the lighting cube as the backdrop: say so instead of failing silently
				std::printf
				(
					"environment %s: the backdrop did not load; the lighting cube is the backdrop\n",
					described.c_str()
				);
			}
		}

		const f64 milliseconds = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();

		std::printf
		(
			"environment %s: specular %u texels, %u mips, %u samples, baked in %.1f ms on %u threads\n",
			described.c_str(),
			desc.m_SpecularSize,
			desc.m_SpecularMipCount,
			desc.m_SpecularSampleCount,
			milliseconds,
			jobs::ThreadCount(jobSystem)
		);

		return true;
	}

	// Adds the lights named by --light (a comma separated list) to the viewer. "model" is already there (ViewerSetModel adds the
	// file's lights), "none" removes everything first. The sun matches the procedural sky; the point and the spot light are placed
	// relative to the model so any model gets a visible effect.
	void ApplyLightOption(render::ModelViewer& viewer, const std::string& names, const core::Sphere& bounds, f32 sunScale)
	{
		// illuminance of about 6 lux at one radius
		constexpr f32 POINT_LIGHT_CANDELA_PER_SQUARE_RADIUS = 6.0f;
		// a spot light is this many times the point light's candela, its cone is narrow
		constexpr f32 SPOT_CANDELA_FACTOR = 3.0f;
		constexpr f32 SPOT_INNER_CONE = 0.25f;
		constexpr f32 SPOT_OUTER_CONE = 0.45f;
		const render::SkyDesc sky;
		size_t begin = 0;

		while (begin <= names.size())
		{
			size_t end = names.find(',', begin);
			end = end == std::string::npos ? names.size() : end;
			const std::string name = names.substr(begin, end - begin);
			const f32 radius = std::fmax(bounds.m_Radius, 1e-3f);
			const bool hasName = !name.empty();
			const bool isModelName = name == "model";

			if (name == "none")
			{
				render::ViewerClearLights(viewer);
			}
			else if (name == "sun")
			{
				render::ViewerAddLight
				(
					viewer,
					render::MakeSunLight
					(
						render::Vec3Of(sky.m_SunDirection),
						render::Vec3Of(sky.m_SunRadiance) * sunScale,
						sky.m_SunAngularRadius
					)
				);
			}
			else if (name == "point")
			{
				const core::Vec3 position = bounds.m_Center +
					core::Vec3
					{
						.x = -0.6f,
						.y = 0.7f,
						.z = 0.8f,
					} * radius;
				render::ViewerAddLight
				(
					viewer,
					render::MakePointLight(position, POINT_LIGHT_CANDELA_PER_SQUARE_RADIUS * radius * radius)
				);
			}
			else if (name == "spot")
			{
				const core::Vec3 position = bounds.m_Center +
					core::Vec3
					{
						.x = 0.5f,
						.y = 1.2f,
						.z = 1.2f,
					} * radius;
				const core::Vec3 direction = bounds.m_Center - position;
				render::ViewerAddLight
				(
					viewer,
					render::MakeSpotLight
					(
						position,
						direction,
						POINT_LIGHT_CANDELA_PER_SQUARE_RADIUS * radius * radius * SPOT_CANDELA_FACTOR,
						SPOT_INNER_CONE,
						SPOT_OUTER_CONE
					)
				);
			}
			else if (hasName && !isModelName)
			{
				std::fprintf(stderr, "prismlab_render: unknown --light %s (model|none|sun|point|spot)\n", name.c_str());
			}

			begin = end + 1;
		}
	}

	constexpr u32 VIEWER_WORKER_THREADS = 3; // job system threads for loading a model in this tool

	// What the viewer benchmark collects.
	struct ViewerBenchRun
	{
		std::vector<render::ViewerFrameCost> m_Frames; // the measured frames, warm-up left out
		u32 m_InstanceCount = 0;
		render::FrameStats m_FrameDataStats;
	};

	// One full turn of the camera around the model, `options.m_FrameCount` frames, each saved as <directory>/frame_<n>.png. The orbit
	// starts at the view's own yaw, so the last frame stops one step short of the first: the clip loops without a repeated picture.
	bool RenderViewerTurntable(
		const FormatOptions& options,
		render::ModelViewer& viewer,
		render::ViewerCamera view,
		std::vector<u8>& rgba
	)
	{
		std::error_code error;
		std::filesystem::create_directories(reinterpret_cast<const char8_t*>(options.m_TurntableDirectory), error); // UTF-8

		if (error) // say why (a file in the way, no permission) instead of "frame 0 failed"
		{
			std::fprintf
			(
				stderr,
				"prismlab_render: cannot create %s: %s\n",
				options.m_TurntableDirectory,
				error.message().c_str()
			);

			return false;
		}

		const f32 startYaw = view.m_Yaw;

		for (u32 frame = 0; frame < options.m_FrameCount; ++frame)
		{
			view.m_Yaw = startYaw +
				2.0f * core::PI * static_cast<f32>(frame) / static_cast<f32>(options.m_FrameCount);

			char path[1024];
			std::snprintf(path, sizeof path, "%s/frame_%04u.png", options.m_TurntableDirectory, frame);

			bool isFrameSaved = render::ViewerRender(viewer, view, &rgba);

			if (isFrameSaved)
			{
				isFrameSaved = render::gputest::SavePNG(path, rgba, options.m_Size, options.m_Size);
			}

			if (!isFrameSaved)
			{
				std::fprintf(stderr, "prismlab_render: turntable frame %u failed (%s)\n", frame, path);

				return false;
			}
		}

		std::printf("turntable: %u frames in %s\n", options.m_FrameCount, options.m_TurntableDirectory);

		return true;
	}

	// The benchmark's frames: the camera orbits from the --yaw it starts at. With --screenshot one more frame,
	// outside the measurement, is read back into `rgba`.
	bool RenderViewerBenchFrames(
		const FormatOptions& options,
		render::ModelViewer& viewer,
		render::ViewerCamera view,
		std::vector<u8>& rgba,
		ViewerBenchRun& run
	)
	{
		run.m_Frames.reserve(options.m_FrameCount);

		for (u32 frame = 0; frame < options.m_FrameCount + BENCH_WARMUP_FRAMES; ++frame)
		{
			view.m_Yaw = options.m_Yaw + BENCH_ORBIT_PER_FRAME * static_cast<f32>(frame);
			view.m_EnvironmentRotation = options.m_EnvironmentYaw;
			view.m_BackgroundPeak = options.m_BackgroundPeak;

			if (!render::ViewerRender(viewer, view, nullptr))
			{
				return false;
			}

			if (frame >= BENCH_WARMUP_FRAMES)
			{
				run.m_Frames.push_back(viewer.m_FrameCost);
			}
		}

		const bool isScreenshotWanted = options.m_ScreenshotPath != nullptr;

		if (!isScreenshotWanted)
		{
			return true;
		}

		BeginCapturedFrame(options);
		const bool isRendered = render::ViewerRender(viewer, view, &rgba);
		EndCapturedFrame(options);

		return isRendered;
	}

	// The golden runs of the earlier scenes keep their small bake and no bloom: they check the lighting and the tone curve, and
	// they keep the small bake so the stored pictures stay comparable. They also sample their textures as RGBA8 on every GPU (the
	// ModelViewer.h contract for golden images): compressed, the normal map decodes from BC5 on desktop GPUs but from ASTC 4x4 on
	// ARM Mali GPUs, so the bumps would differ by codec.
	bool IsStoredGoldenRun(const FormatOptions& options)
	{
		return options.m_ViewerGoldenPath != nullptr ||
			options.m_ViewerLightsGoldenPath != nullptr ||
			options.m_ViewerAlphaGoldenPath != nullptr ||
			options.m_ViewerCoatGoldenPath != nullptr ||
			options.m_ViewerNormalGoldenPath != nullptr;
	}

	// Fills `model` from `modelName`: a built-in scene or a glTF file. False (after reporting it) when the file cannot be imported.
	bool LoadViewerModel(
		const FormatOptions& options,
		const char* modelName,
		jobs::JobSystem& jobSystem,
		render::ModelAsset& model
	)
	{
		if (std::strcmp(modelName, "grid") == 0)
		{
			model = render::MakeMaterialGridModel(VIEWER_GRID_COLUMNS, VIEWER_GRID_ROWS);
		}
		else if (std::strcmp(modelName, "lit-grid") == 0)
		{
			model = render::MakeLitGridModel(VIEWER_GRID_COLUMNS, VIEWER_GRID_ROWS);
		}
		else if (std::strcmp(modelName, "alpha-blend") == 0)
		{
			model = render::MakeAlphaBlendModel();
		}
		else if (std::strcmp(modelName, "transmission") == 0)
		{
			model = render::MakeTransmissionModel();
		}
		else if (std::strcmp(modelName, "clearcoat-transform") == 0)
		{
			model = render::MakeClearcoatTransformModel();
		}
		else if (std::strcmp(modelName, "normal-map") == 0)
		{
			model = render::MakeNormalMapModel();

			if (options.m_AreTangentsGenerated)
			{
				render::GenerateModelTangents(model, &jobSystem);
			}
		}
		else
		{
			render::GLTFReport report;
			render::GLTFImportOptions importOptions = { .m_Jobs = &jobSystem };
			importOptions.m_MeshOptions.m_LodCount = options.m_LodCount;
			importOptions.m_AreTangentsGenerated = options.m_AreTangentsGenerated;

			if (!render::ImportGLTFFile(modelName, model, report, importOptions))
			{
				std::fprintf(stderr, "prismlab_render: %s\n", report.m_Error.c_str());

				return false;
			}

			for (const std::string& warning : report.m_Warnings)
			{
				std::printf("warning: %s\n", warning.c_str());
			}

			const render::OptimizeReport& optimized = report.m_MeshOptimization;
			std::printf
			(
				"meshes: vertex cache ACMR %.3f -> %.3f, fetch overfetch %.3f -> %.3f, %u LOD levels\n",
				optimized.m_Before.m_AverageCacheMissRatio,
				optimized.m_After.m_AverageCacheMissRatio,
				optimized.m_Before.m_Overfetch,
				optimized.m_After.m_Overfetch,
				optimized.m_LodLevelCount
			);
		}

		return true;
	}

	// Opens the device for the viewer. False (after reporting the skip) when there is none.
	bool CreateViewerDevice(const FormatOptions& options, render::Device& device)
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

			return false;
		}

		return true;
	}

	// Bakes the environment and gives the viewer its model, environment and bloom. False when any of that fails.
	bool SetUpViewerScene(
		const FormatOptions& options,
		const char* environment,
		const render::ModelAsset& model,
		jobs::JobSystem& jobSystem,
		render::ModelViewer& viewer
	)
	{
		const bool isStoredGolden = IsStoredGoldenRun(options);
		viewer.m_IsTextureCompressionEnabled = !isStoredGolden;
		render::BakedIBL ibl;
		const char* searchDirectory = nullptr;

		if (!options.m_EnvironmentSearchDirectory.empty())
		{
			searchDirectory = options.m_EnvironmentSearchDirectory.c_str();
		}

		bool ready = BuildEnvironment
		(
			environment,
			searchDirectory,
			!isStoredGolden,
			options.m_IBLSize,
			options.m_BackgroundSize,
			jobSystem,
			ibl
		);

		if (ready)
		{
			ready = render::ViewerSetModel(viewer, model, &jobSystem);
		}

		if (ready)
		{
			ready = render::ViewerSetEnvironment(viewer, ibl);
		}

		render::ViewerBloomSettings bloom;
		bloom.m_IsEnabled = options.m_IsBloomEnabled && !isStoredGolden;

		if (options.m_BloomIntensity >= 0.0f)
		{
			bloom.m_Intensity = options.m_BloomIntensity;
		}

		render::ViewerSetBloom(viewer, bloom);

		return ready;
	}

	// Renders what the options ask for: the benchmark frames, a turntable, or one picture.
	bool RenderViewerOutput(
		const FormatOptions& options,
		render::ModelViewer& viewer,
		const render::ViewerCamera& view,
		std::vector<u8>& rgba,
		ViewerBenchRun* benchmark
	)
	{
		if (benchmark != nullptr)
		{
			return RenderViewerBenchFrames(options, viewer, view, rgba, *benchmark);
		}

		if (options.m_TurntableDirectory != nullptr)
		{
			return RenderViewerTurntable(options, viewer, view, rgba);
		}

		BeginCapturedFrame(options);
		const bool isRendered = render::ViewerRender(viewer, view, &rgba);
		EndCapturedFrame(options);

		if (!isRendered)
		{
			std::printf("FAIL: the viewer drew no picture of %u pixels a side\n", viewer.m_Width);
		}

		return isRendered;
	}

	// False, with the reason printed, when the model has glass and the copy of the scene behind it does not fit into a texture:
	// that copy is wider than the picture.
	bool CheckGlassPictureSide(const render::Device& device, const render::ModelViewer& viewer)
	{
		const u32 side = viewer.m_Width; // the pictures of this tool are square
		const u32 maxSide = device.m_Capabilities.m_MaxTextureSide;
		bool hasGlass = false;

		for (const render::ViewerMaterial& material : viewer.m_Materials)
		{
			hasGlass = hasGlass || material.m_IsTransmissive;
		}

		const bool isFitting = render::DoesSceneColorAtlasFit(side, maxSide);

		if (!hasGlass || isFitting)
		{
			return true;
		}

		std::printf
		(
			"FAIL: a picture of %u pixels a side with glass needs a texture %u wide, more than this GPU has (%u)\n",
			side,
			render::SceneColorAtlasWidth(side),
			maxSide
		);

		return false;
	}

	// Applies the shadow settings, renders what the options ask for, and takes the device verdict. False at the first failure.
	bool RenderViewerChecked(
		const FormatOptions& options,
		const render::Device& device,
		render::ModelViewer& viewer,
		const render::ViewerCamera& view,
		const render::ShadowSettings& shadow,
		std::vector<u8>& rgba,
		ViewerBenchRun* benchmark
	)
	{
		if (!render::ViewerSetShadowSettings(viewer, shadow))
		{
			return false;
		}

		if (!CheckGlassPictureSide(device, viewer))
		{
			return false;
		}

		if (!RenderViewerOutput(options, viewer, view, rgba, benchmark))
		{
			return false;
		}

		return IsDeviceRunClean(device);
	}

	// Renders `modelName` ("grid" or a glTF file) in `environment` into `rgba` (size x size). With `benchmark` it renders the
	// benchmark's frames instead of one picture.
	int RenderViewer(
		const FormatOptions& options,
		const char* modelName,
		const char* environment,
		u32 size,
		std::vector<u8>& rgba,
		std::string& backend,
		ViewerBenchRun* benchmark = nullptr
	)
	{
		render::Device device;

		if (!CreateViewerDevice(options, device))
		{
			return EXIT_SKIPPED;
		}

		if (!CheckPictureSide(device, size))
		{
			render::DestroyDevice(device);

			return 1;
		}

		char defaultDir[512];
		render::DefaultShaderDirectory(defaultDir, sizeof defaultDir);
		render::ModelViewer viewer;

		if (!render::CreateModelViewer
			(
				viewer,
				device,
				size,
				size,
				options.m_ShaderDirectory ? options.m_ShaderDirectory : defaultDir,
				core::HeapAllocator(),
				options.m_HdrFormat
			))
		{
			render::DestroyDevice(device);

			return ReportMissingShaders(options);
		}

		// which HDR target the run measured (an A/B of --hdr-format on a phone reads it from the log)
		std::printf("hdr format: %s\n", render::TextureFormatName(viewer.m_HdrFormat));

		// The app owns the job system: image decoding and mip generation of the model run on it.
		jobs::JobSystem jobSystem({ .m_WorkerThreadCount = VIEWER_WORKER_THREADS });
		render::ModelAsset model;

		if (!LoadViewerModel(options, modelName, jobSystem, model))
		{
			render::DestroyModelViewer(viewer);
			render::DestroyDevice(device);

			return 1;
		}

		if (benchmark != nullptr)
		{
			if (options.m_HasInstanceCount)
			{
				render::RepeatModelInstances(model, std::max(options.m_InstanceCount, 1u));
			}

			benchmark->m_InstanceCount = static_cast<u32>(model.m_Instances.size());
		}

		const bool ready = SetUpViewerScene(options, environment, model, jobSystem, viewer);
		render::ViewerCamera view;
		view.m_Yaw = options.m_Yaw;
		view.m_EnvironmentRotation = options.m_EnvironmentYaw;
		view.m_BackgroundPeak = options.m_BackgroundPeak;
		view.m_Pitch = options.m_Pitch;
		view.m_Exposure = options.m_Exposure;
		view.m_DistanceScale = options.m_DistanceScale;
		render::ShadowSettings shadow;
		shadow.m_IsEnabled = options.m_IsShadowEnabled;
		shadow.m_Resolution = options.m_ShadowSize;

		if (ready)
		{
			ApplyLightOption(viewer, options.m_Light, model.m_BoundingSphere, options.m_SunScale);
		}

		bool ok = ready;

		if (ok)
		{
			ok = RenderViewerChecked(options, device, viewer, view, shadow, rgba, benchmark);
		}

		backend = render::GetBackendName(device);

		if (benchmark != nullptr)
		{
			render::CopyFrameDataStats(device, benchmark->m_FrameDataStats);
		}

		render::DestroyModelViewer(viewer);
		render::DestroyDevice(device);

		return ok ? 0 : 1;
	}

	int RunViewer(const FormatOptions& options)
	{
		std::vector<u8> rgba;
		std::string backend;

		if (const int code = RenderViewer(options, options.m_ViewerModel, options.m_Environment, options.m_Size, rgba, backend))
		{
			return code;
		}

		if (options.m_TurntableDirectory != nullptr)
		{
			return 0; // the frames are saved
		}

		if (options.m_ScreenshotPath == nullptr)
		{
			std::printf("rendered %s on %s (no --screenshot: nothing saved)\n", options.m_ViewerModel, backend.c_str());

			return 0;
		}

		std::printf
		(
			"viewer %s in %s on %s -> %s\n",
			options.m_ViewerModel,
			options.m_Environment,
			backend.c_str(),
			options.m_ScreenshotPath
		);

		return render::gputest::SavePNG(options.m_ScreenshotPath, rgba, options.m_Size, options.m_Size) ? 0 : 1;
	}

	// Start from defaults so new picture options cannot change a stored golden.
	// Keep backend and tier coverage, shader lookup and the paths that identify the golden fixtures.
	[[nodiscard]] FormatOptions MakeGoldenOptions(const FormatOptions& options)
	{
		FormatOptions golden;
		golden.m_Backend = options.m_Backend;
		golden.m_DisabledTiers = options.m_DisabledTiers;
		golden.m_ShaderDirectory = options.m_ShaderDirectory;
		golden.m_GoldenPath = options.m_GoldenPath;
		golden.m_ViewerGoldenPath = options.m_ViewerGoldenPath;
		golden.m_ViewerStudioGoldenPath = options.m_ViewerStudioGoldenPath;
		golden.m_ViewerLightsGoldenPath = options.m_ViewerLightsGoldenPath;
		golden.m_ViewerAlphaGoldenPath = options.m_ViewerAlphaGoldenPath;
		golden.m_ViewerCoatGoldenPath = options.m_ViewerCoatGoldenPath;
		golden.m_ViewerNormalGoldenPath = options.m_ViewerNormalGoldenPath;

		return golden;
	}

	int RunViewerGolden(const FormatOptions& options)
	{
		std::vector<u8> rgba;
		std::string backend;
		FormatOptions goldenOptions = MakeGoldenOptions(options);
		goldenOptions.m_Yaw = 0.0f;
		goldenOptions.m_Pitch = 0.0f;

		if (const int code = RenderViewer(goldenOptions, "grid", "sky", VIEWER_GOLDEN_SIZE, rgba, backend))
		{
			return code;
		}

		return CompareWithGolden(rgba, VIEWER_GOLDEN_SIZE, options.m_ViewerGoldenPath, options.m_ShouldWriteGolden, backend);
	}

	// The material grid in the bundled studio environment with HDR bloom: the showcase path (larger IBL, RGBA16F scene, post pass).
	int RunViewerStudioGolden(const FormatOptions& options)
	{
		std::vector<u8> rgba;
		std::string backend;
		FormatOptions goldenOptions = MakeGoldenOptions(options);
		goldenOptions.m_Yaw = 0.0f;
		goldenOptions.m_Pitch = 0.0f;
		goldenOptions.m_IsBloomEnabled = true;
		// The tool is started from a build folder: "studio" is looked up from where the stored picture is (the source tree).
		goldenOptions.m_EnvironmentSearchDirectory =
			std::filesystem::path(options.m_ViewerStudioGoldenPath).parent_path().string();

		if (const int code = RenderViewer(goldenOptions, "grid", "studio", VIEWER_GOLDEN_SIZE, rgba, backend))
		{
			return code;
		}

		return CompareWithGolden
		(
			rgba,
			VIEWER_GOLDEN_SIZE,
			options.m_ViewerStudioGoldenPath,
			options.m_ShouldWriteGolden,
			backend
		);
	}

	// job system threads of --ibl-bench, besides the calling thread
	constexpr u32 IBL_BENCH_WORKERS = 7;

	bool IsSameBake(const render::BakedIBL& a, const render::BakedIBL& b)
	{
		const bool isSameSpecular = a.m_PrefilteredSpecular == b.m_PrefilteredSpecular;
		const bool isSameLut = a.m_BrdfLut == b.m_BrdfLut;
		const bool isSameIrradiance = std::memcmp(a.m_ShIrradiance, b.m_ShIrradiance, sizeof a.m_ShIrradiance) == 0;

		return isSameSpecular && isSameLut && isSameIrradiance;
	}

	// Bakes the environment of --env with the default and the showcase IBLDesc, on one thread and on the job system: prints both
	// times and fails when the two results differ in a byte (the bake is meant to be the same for any thread count).
	int RunIBLBench(const FormatOptions& options)
	{
		render::EnvironmentCube cube;
		std::string described;

		if (!BuildEnvironmentCube(options.m_Environment, nullptr, STUDIO_CUBE_SIZE, cube, described))
		{
			return 1;
		}

		jobs::JobSystem jobSystem({ .m_WorkerThreadCount = IBL_BENCH_WORKERS });
		std::printf
		(
			"ibl bench: %s, source cube %u texels, %u threads%s",
			described.c_str(),
			cube.m_Size,
			jobs::ThreadCount(jobSystem),
			"\n"
		);

		bool isSame = true;
		const render::IBLDesc descs[] = { render::IBLDesc{}, VIEWER_IBL, render::MakeShowcaseIBLDesc() };
		const char* const names[] = { "default", "golden ", "showcase" };

		constexpr u32 IBL_BENCH_CASE_COUNT = 3;

		for (u32 i = 0; i < IBL_BENCH_CASE_COUNT; ++i)
		{
			render::BakedIBL serial;
			render::BakedIBL parallel;
			const auto serialStart = std::chrono::steady_clock::now();
			render::BuildIBL(cube, descs[i], serial, nullptr);
			const auto serialEnd = std::chrono::steady_clock::now();
			render::BuildIBL(cube, descs[i], parallel, &jobSystem);
			const auto parallelEnd = std::chrono::steady_clock::now();
			const f64 serialMs = std::chrono::duration<f64, std::milli>(serialEnd - serialStart).count();

			const f64 parallelMs = std::chrono::duration<f64, std::milli>(parallelEnd - serialEnd).count();

			const bool same = IsSameBake(serial, parallel);
			isSame = isSame && same;
			std::printf
			(
				"  %s: specular %u texels, %u mips, %u samples: %.1f ms on one thread, %.1f ms on the job system (%.1fx), bytes %s\n",
				names[i],
				descs[i].m_SpecularSize,
				descs[i].m_SpecularMipCount,
				descs[i].m_SpecularSampleCount,
				serialMs,
				parallelMs,
				serialMs / std::max(parallelMs, 1e-3),
				same ? "identical" : "DIFFER"
			);
		}

		std::printf
		(
			"%s\n",
			isSame ? "PASS: the bake is the same for any thread count"
				: "FAIL: serial and parallel bakes differ"
		);

		return isSame ? 0 : 1;
	}

	constexpr f32 LIGHTS_GOLDEN_YAW = 0.35f;
	constexpr f32 LIGHTS_GOLDEN_PITCH = 0.5f;
	// the matching sun is subtle next to the sky; the golden wants visible shadows
	constexpr f32 LIGHTS_GOLDEN_SUN_SCALE = 5.0f;

	int RunViewerLightsGolden(const FormatOptions& options)
	{
		std::vector<u8> rgba;
		std::string backend;
		FormatOptions goldenOptions = MakeGoldenOptions(options);
		goldenOptions.m_Yaw = LIGHTS_GOLDEN_YAW;
		goldenOptions.m_Pitch = LIGHTS_GOLDEN_PITCH;
		goldenOptions.m_Light = "sun";
		goldenOptions.m_SunScale = LIGHTS_GOLDEN_SUN_SCALE;
		goldenOptions.m_IsShadowEnabled = true;
		goldenOptions.m_ShadowSize = render::DEFAULT_SHADOW_RESOLUTION;

		if (const int code = RenderViewer(goldenOptions, "lit-grid", "sky", VIEWER_GOLDEN_SIZE, rgba, backend))
		{
			return code;
		}

		return CompareWithGolden
		(
			rgba,
			VIEWER_GOLDEN_SIZE,
			options.m_ViewerLightsGoldenPath,
			options.m_ShouldWriteGolden,
			backend
		);
	}

	constexpr f32 ALPHA_GOLDEN_YAW = 0.3f;
	constexpr f32 ALPHA_GOLDEN_PITCH = 0.25f;
	constexpr f32 COAT_GOLDEN_YAW = 0.0f;
	constexpr f32 COAT_GOLDEN_PITCH = 0.0f;

	// One of the material-feature scenes against its stored image. The alpha scene is lit by the sun with a shadow map, so the
	// alpha-masked card's cut-out shadow and the missing shadows of the blended panes are in the picture.
	int RunViewerSceneGolden(
		const FormatOptions& options,
		const char* scene,
		const char* goldenPath,
		f32 yaw,
		f32 pitch,
		const char* light
	)
	{
		std::vector<u8> rgba;
		std::string backend;
		FormatOptions goldenOptions = MakeGoldenOptions(options);
		goldenOptions.m_Yaw = yaw;
		goldenOptions.m_Pitch = pitch;
		goldenOptions.m_Light = light;
		goldenOptions.m_SunScale = LIGHTS_GOLDEN_SUN_SCALE;
		goldenOptions.m_IsShadowEnabled = true;
		goldenOptions.m_ShadowSize = render::DEFAULT_SHADOW_RESOLUTION;

		if (const int code = RenderViewer(goldenOptions, scene, "sky", VIEWER_GOLDEN_SIZE, rgba, backend))
		{
			return code;
		}

		return CompareWithGolden(rgba, VIEWER_GOLDEN_SIZE, goldenPath, options.m_ShouldWriteGolden, backend);
	}

	// The normal-mapped sphere with the vertex tangent frame (MikkTSpace) against its stored image, and against the same scene drawn with
	// the screen-space derivative frame: two independent ways to build the frame must agree, so a flipped tangent or bitangent (domes
	// that look like dents) fails here even though a stored image would have been written from the same wrong result.
	constexpr f64 NORMAL_FRAME_MAX_MEAN_DIFFERENCE = 3.0; // of 255, over the RGB channels

	int RunViewerNormalMapGolden(const FormatOptions& options)
	{
		FormatOptions goldenOptions = MakeGoldenOptions(options);
		goldenOptions.m_Yaw = 0.4f;
		goldenOptions.m_Pitch = 0.3f;
		goldenOptions.m_Light = "sun";
		goldenOptions.m_SunScale = LIGHTS_GOLDEN_SUN_SCALE;
		goldenOptions.m_IsShadowEnabled = false;
		std::vector<u8> withTangents;
		std::vector<u8> withDerivatives;
		std::string backend;
		goldenOptions.m_AreTangentsGenerated = true;

		if (const int code = RenderViewer(goldenOptions, "normal-map", "sky", VIEWER_GOLDEN_SIZE, withTangents, backend))
		{
			return code;
		}

		goldenOptions.m_AreTangentsGenerated = false;

		if (const int code = RenderViewer(goldenOptions, "normal-map", "sky", VIEWER_GOLDEN_SIZE, withDerivatives, backend))
		{
			return code;
		}

		f64 sum = 0.0;

		for (size_t i = 0; i < withTangents.size(); i += 4)
		{
			for (size_t c = 0; c < 3; ++c)
			{
				sum += std::fabs(static_cast<f64>(withTangents[i + c]) - static_cast<f64>(withDerivatives[i + c]));
			}
		}

		const f64 mean = sum / (static_cast<f64>(withTangents.size() / 4) * 3.0);
		std::printf
		(
			"normal map on %s: vertex tangents vs derivative frame, mean difference %.3f of 255 (limit %.1f)\n",
			backend.c_str(),
			mean,
			NORMAL_FRAME_MAX_MEAN_DIFFERENCE
		);

		if (mean > NORMAL_FRAME_MAX_MEAN_DIFFERENCE)
		{
			std::printf("FAIL: the two tangent frames disagree\n");

			return 1;
		}

		return CompareWithGolden
		(
			withTangents,
			VIEWER_GOLDEN_SIZE,
			options.m_ViewerNormalGoldenPath,
			options.m_ShouldWriteGolden,
			backend
		);
	}

	// ------------------------------------------------------------------------------------------------ stress scene
	f32 Median(std::vector<f32> values)
	{
		if (values.empty())
		{
			return 0.0f;
		}

		std::sort(values.begin(), values.end());
		const size_t middle = values.size() / 2;

		// an even count has two middle values: their mean, not the upper one
		if (values.size() % 2 == 0)
		{
			return 0.5f * (values[middle - 1] + values[middle]);
		}

		return values[middle];
	}

	// Nearest-rank 95th percentile: 95 of 100 values are at or below it.
	f32 Percentile95(std::vector<f32> values)
	{
		if (values.empty())
		{
			return 0.0f;
		}

		std::sort(values.begin(), values.end());

		return values[(values.size() * 95 + 99) / 100 - 1];
	}

	// ------------------------------------------------------------------------------------------------ viewer benchmark
	struct ViewerBenchStage
	{
		const char* m_Name = "";
		f32 render::ViewerFrameCost::* m_Milliseconds = nullptr;
	};

	constexpr ViewerBenchStage VIEWER_BENCH_STAGES[] =
	{
		{ .m_Name = "setup (camera, lights, shadow fit)",
			.m_Milliseconds = &render::ViewerFrameCost::m_SetupMs },
		{ .m_Name = "begin frame", .m_Milliseconds = &render::ViewerFrameCost::m_BeginFrameMs },
		{ .m_Name = "draw lists", .m_Milliseconds = &render::ViewerFrameCost::m_DrawListMs },
		{ .m_Name = "frame graph (declare, compile)",
			.m_Milliseconds = &render::ViewerFrameCost::m_GraphMs },
		{ .m_Name = "record commands", .m_Milliseconds = &render::ViewerFrameCost::m_RecordMs },
		{ .m_Name = "submit and GPU wait", .m_Milliseconds = &render::ViewerFrameCost::m_SubmitMs },
		{ .m_Name = "total", .m_Milliseconds = &render::ViewerFrameCost::m_TotalMs },
	};

	// The viewer benchmark's table: median and p95 of each CPU stage over the measured frames, then the last frame's counters.
	void PrintViewerBenchStages(const ViewerBenchRun& run)
	{
		const render::ViewerFrameCost& last = run.m_Frames.back(); // --frames is at least 1
		std::printf("| CPU stage | median ms | p95 ms |\n");
		std::printf("|---|---:|---:|\n");
		std::vector<f32> values;

		for (const ViewerBenchStage& stage : VIEWER_BENCH_STAGES)
		{
			values.clear();

			for (const render::ViewerFrameCost& frame : run.m_Frames)
			{
				values.push_back(frame.*stage.m_Milliseconds);
			}

			std::printf("| %s | %.4f | %.4f |\n", stage.m_Name, Median(values), Percentile95(values));
		}

		std::printf
		(
			"last frame: %u draw calls, %u uniform pushes, %llu vertex uniform bytes, %llu fragment uniform bytes\n",
			last.m_DrawCalls,
			last.m_UniformPushes,
			static_cast<unsigned long long>(last.m_VertexUniformBytes),
			static_cast<unsigned long long>(last.m_FragmentUniformBytes)
		);
	}

	// The frame-data buffers' peaks per slot and over the run's lifetime.
	void PrintViewerBenchFrameData(const render::FrameStats& frameData)
	{
		for (u32 slot = 0; slot < frameData.m_FrameDataSlotCount; ++slot)
		{
			std::printf
			(
				"frame-data slot %u: peak %u / %u bytes, %u rollovers\n",
				slot,
				frameData.m_FrameDataPeakBytes[slot],
				frameData.m_FrameDataCapacityBytes[slot],
				frameData.m_FrameDataRollovers[slot]
			);
		}

		if (frameData.m_FrameDataSlotCount != 0)
		{
			std::printf
			(
				"frame-data lifetime peaks: %u bytes used, %u bytes capacity, %u rollovers\n",
				frameData.m_FrameDataLifetimePeakBytes,
				frameData.m_FrameDataLifetimePeakCapacityBytes,
				frameData.m_FrameDataLifetimePeakRollovers
			);
		}
	}

	int RunViewerBench(const FormatOptions& options)
	{
		std::vector<u8> rgba;
		std::string backend;
		ViewerBenchRun run;

		if (const int code =
				RenderViewer(options, options.m_ViewerModel, options.m_Environment, options.m_Size, rgba, backend, &run))
		{
			return code;
		}

		std::printf
		(
			"viewer bench %s on %s: %u x %u pixels, %u instances, %u frames after %u warm-up frames\n",
			options.m_ViewerModel,
			backend.c_str(),
			options.m_Size,
			options.m_Size,
			run.m_InstanceCount,
			static_cast<u32>(run.m_Frames.size()),
			BENCH_WARMUP_FRAMES
		);

		PrintViewerBenchStages(run);
		PrintViewerBenchFrameData(run.m_FrameDataStats);

		if (options.m_ScreenshotPath != nullptr)
		{
			if (!render::gputest::SavePNG(options.m_ScreenshotPath, rgba, options.m_Size, options.m_Size))
			{
				std::fprintf(stderr, "prismlab_render: cannot write %s\n", options.m_ScreenshotPath);

				return 1;
			}

			std::printf("screenshot %s\n", options.m_ScreenshotPath);
		}

		return 0;
	}

	struct BenchResult
	{
		const char* m_Label = "";
		f32 m_BuildMs = 0.0f; // adding all instances
		f32 m_CullMs = 0.0f;
		f32 m_SortMs = 0.0f;
		f32 m_StreamMs = 0.0f;
		f32 m_CpuMs = 0.0f;
		u32 m_VisibleCount = 0;
		u32 m_DrawCount = 0;
		// draw stream words + instance row list, what the CPU hands to the GPU path each frame
		u32 m_StreamBytes = 0;
	};

	render::CullView MakeOrbitCullView(u32 count, f32 spacing, f32 aspect, u32 frame)
	{
		const render::StressCameraState camera =
			render::MakeStressCamera(count, spacing, aspect, BENCH_ORBIT_PER_FRAME * static_cast<f32>(frame));

		return render::MakeCullView
		(
			camera.m_ViewProjection,
			camera.m_Position,
			camera.m_FarDistance,
			render::PassType::FORWARD
		);
	}

	BenchResult BenchDOD(render::StressScene& scene, const render::StressDesc& desc, u32 frames, f32 aspect, f32 animatePercent)
	{
		BenchResult result;
		result.m_Label = "DOD";
		render::FrameScratch scratch;
		render::DrawList stream;
		std::vector<f32> cullMs, sort, streamMs, total;

		for (u32 frame = 0; frame < frames + BENCH_WARMUP_FRAMES; ++frame)
		{
			render::FrameStats stats;

			if (animatePercent > 0.0f)
			{
				render::AnimateStressScene(scene, frame, animatePercent);
				render::ClearDirty(scene.m_Instances.m_DirtyRows);
			}

			render::PrepareDrawStream
			(
				scene.m_Instances,
				scene.m_Materials,
				MakeOrbitCullView(desc.m_InstanceCount, desc.m_Spacing, aspect, frame),
				scratch,
				stream,
				stats
			);

			if (frame >= BENCH_WARMUP_FRAMES)
			{
				cullMs.push_back(stats.m_CullMs);
				sort.push_back(stats.m_SortMs);
				streamMs.push_back(stats.m_StreamMs);
				total.push_back(stats.m_CpuMs);
				result.m_VisibleCount = stats.m_InstancesVisible;
				result.m_DrawCount = stats.m_DrawCalls;
				result.m_StreamBytes = (stats.m_StreamWords + stats.m_InstancesVisible) * 4;
			}
		}

		result.m_CullMs = Median(cullMs);
		result.m_SortMs = Median(sort);
		result.m_StreamMs = Median(streamMs);
		result.m_CpuMs = Median(total);

		return result;
	}

	render::StressDesc MakeStressDesc(const FormatOptions& options)
	{
		render::StressDesc desc = { .m_InstanceCount = options.m_InstanceCount,
			.m_MeshCount = options.m_MeshCount };

		if (options.m_MaterialVariants != 0)
		{
			desc.m_MaterialVariantCount = options.m_MaterialVariants;
		}

		// One variant is the identity tint: the models keep their own colours.
		if (options.m_IsTintOff)
		{
			desc.m_MaterialVariantCount = 1;
		}

		return desc;
	}

	int RunStressBench(const FormatOptions& options)
	{
		const render::StressDesc desc = MakeStressDesc(options);
		const f32 aspect = static_cast<f32>(options.m_Width) / static_cast<f32>(options.m_Height);
		render::StressScene scene;
		const f64 buildStart = render::GetTimeInSeconds();
		render::CreateStressScene(scene, desc, aspect);
		const f32 dodBuildMs = static_cast<f32>((render::GetTimeInSeconds() - buildStart) * 1000.0);
		std::vector<BenchResult> results;
		results.push_back(BenchDOD(scene, desc, options.m_FrameCount, aspect, options.m_AnimatePercent));

		results.back().m_BuildMs = dodBuildMs;
		std::printf("| instances | version | build ms | cull ms | keys+sort ms | stream ms | CPU ms | visible | draws | "
					"bytes/frame |\n");

		std::printf("|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|\n");

		for (const BenchResult& r : results)
		{
			std::printf
			(
				"| %u | %s | %.2f | %.3f | %.3f | %.3f | %.3f | %u | %u | %u |\n",
				options.m_InstanceCount,
				r.m_Label,
				r.m_BuildMs,
				r.m_CullMs,
				r.m_SortMs,
				r.m_StreamMs,
				r.m_CpuMs,
				r.m_VisibleCount,
				r.m_DrawCount,
				r.m_StreamBytes
			);
		}

		render::DestroyStressScene(scene);

		return 0;
	}

	// --models a.glb,b.glb: loads each model into `models` (grid = the built-in material grid). False (after reporting it)
	// when a file cannot be imported.
	bool LoadShowcaseModels(const char* modelList, u32 lodCount, std::vector<render::ModelAsset>& models)
	{
		const std::string list = modelList;

		for (size_t start = 0; start <= list.size();)
		{
			const size_t comma = std::min(list.find(',', start), list.size());
			const std::string path = list.substr(start, comma - start);
			start = comma + 1;
			render::ModelAsset model;
			render::GLTFReport report;
			render::GLTFImportOptions importOptions;
			importOptions.m_MeshOptions.m_LodCount = lodCount;

			if (path == "grid")
			{
				model = render::MakeMaterialGridModel(3, 3);
			}
			else if (!render::ImportGLTFFile(path.c_str(), model, report, importOptions))
			{
				std::fprintf(stderr, "prismlab_render: %s: %s\n", path.c_str(), report.m_Error.c_str());

				return false;
			}

			for (const std::string& warning : report.m_Warnings)
			{
				std::printf("warning: %s: %s\n", path.c_str(), warning.c_str());
			}

			for (const std::string& loss : render::FindShowcaseLosses(model))
			{
				std::printf("warning: %s: the showcase is simpler than the viewer: %s\n", path.c_str(), loss.c_str());
			}

			models.push_back(std::move(model));
		}

		return true;
	}

	// The scene of the GPU stress run: the stress lattice, or with --models copies of those models (showcase). 0 = ok.
	int MakeSceneForRun(
		const FormatOptions& options,
		render::Device& device,
		jobs::JobSystem& jobSystem,
		render::StressScene& scene,
		const render::StressDesc& desc,
		f32 aspect
	)
	{
		if (options.m_Models == nullptr)
		{
			render::CreateStressScene(scene, desc, aspect);

			return 0;
		}

		std::vector<render::ModelAsset> showcaseModels; // kept alive until the pointers are used

		if (!LoadShowcaseModels(options.m_Models, options.m_LodCount, showcaseModels))
		{
			return 1;
		}

		std::vector<const render::ModelAsset*> pointers;

		for (const render::ModelAsset& model : showcaseModels)
		{
			pointers.push_back(&model);
		}

		render::ShowcaseTextures showcaseTextures;

		if (!render::CreateModelShowcase(scene, pointers, desc, aspect, core::HeapAllocator(), &showcaseTextures))
		{
			std::fprintf(stderr, "prismlab_render: the showcase could not be built\n");

			return 1;
		}

		// The textures go into the bindless heap; the device frees them with its pools.
		std::vector<render::TextureHandle> showcaseTextureHandles;

		if (!render::UploadShowcaseTextures(device, scene, pointers, showcaseTextures, &jobSystem, showcaseTextureHandles))
		{
			std::fprintf(stderr, "prismlab_render: the showcase textures need native Vulkan with the bindless tier\n");

			return 1;
		}

		return 0;
	}

	// The sum of one channel over the factor x factor block of the source picture that becomes pixel (x, y).
	u32 SumBlockChannel(const std::vector<u8>& source, size_t sourceRowBytes, u32 factor, u32 x, u32 y, u32 channel)
	{
		u32 sum = 0;

		for (u32 sy = 0; sy < factor; ++sy)
		{
			for (u32 sx = 0; sx < factor; ++sx)
			{
				sum += source
					[(static_cast<size_t>(y) * factor + sy) * sourceRowBytes + (static_cast<size_t>(x) * factor + sx) * 4 +
					 channel];
			}
		}

		return sum;
	}

	// Averages the factor x factor block that becomes pixel (x, y), channel by channel, into `out`.
	void DownsamplePixel(
		std::vector<u8>& out,
		const std::vector<u8>& source,
		size_t sourceRowBytes,
		u32 width,
		u32 factor,
		u32 x,
		u32 y
	)
	{
		const u32 sampleCount = factor * factor;

		for (u32 c = 0; c < 4; ++c)
		{
			const u32 sum = SumBlockChannel(source, sourceRowBytes, factor, x, y, c);
			out[(static_cast<size_t>(y) * width + x) * 4 + c] = static_cast<u8>((sum + sampleCount / 2) / sampleCount);
		}
	}

	// Averages each factor x factor block of an RGBA8 picture of (width * factor) x (height * factor) into one pixel. The
	// values are averaged as stored (sRGB), which keeps thin dark silhouettes from fading.
	std::vector<u8> DownsamplePicture(const std::vector<u8>& source, u32 width, u32 height, u32 factor)
	{
		std::vector<u8> out(static_cast<size_t>(width) * height * 4);
		const size_t sourceRowBytes = static_cast<size_t>(width) * factor * 4;

		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				DownsamplePixel(out, source, sourceRowBytes, width, factor, x, y);
			}
		}

		return out;
	}

	void ConfigureStressCullMode(render::Renderer& renderer, render::Device& device, const FormatOptions& options)
	{
		char defaultDir[512];
		render::DefaultShaderDirectory(defaultDir, sizeof defaultDir);
		const char* shaderDir = options.m_ShaderDirectory ? options.m_ShaderDirectory : defaultDir;
		const render::GPUCullingProbe probe = render::ProbeGPUCulling(device, shaderDir);
		std::printf
		(
			"GPU-driven probe: supported %d, recommended %d (%s)\n",
			probe.m_IsSupported,
			probe.m_IsRecommended,
			probe.m_Reason
		);

		// --cull cpu / gpu as asked; auto (also when --cull is not given) follows the probe's recommendation.
		renderer.m_CullMode = render::ChooseCullMode(options.m_CullMode.c_str(), probe);
		std::printf
		(
			"culling: %s\n",
			renderer.m_CullMode == render::CullMode::GPU
				? "gpu"
				: (renderer.m_CullMode == render::CullMode::AUTO ? "auto (gpu from the crossover)" : "cpu")
		);

		bool isGPUCullingUnavailable = false;

		if (renderer.m_CullMode != render::CullMode::CPU)
		{
			isGPUCullingUnavailable = !render::EnableGPUCulling(renderer, shaderDir);
		}

		if (isGPUCullingUnavailable)
		{
			std::printf("GPU culling not available, using the CPU path\n");
		}

		renderer.m_Occlusion.m_IsEnabled = options.m_IsOcclusionOn;

		if (options.m_IsOcclusionOn && renderer.m_CullMode == render::CullMode::CPU)
		{
			std::printf("--occlusion on needs --cull gpu (or auto): occlusion culling is part of the GPU path\n");
		}

		renderer.m_UsesPackedInstances = options.m_UsesPackedInstances;

		const bool hasNoPackedPipeline = core::IsNullHandle(renderer.m_PackedPipeline);
		const bool hasBindlessPipeline = !core::IsNullHandle(renderer.m_BindlessPipeline);

		if (options.m_UsesPackedInstances && (hasNoPackedPipeline || hasBindlessPipeline))
		{
			std::printf("--packed-instances on has no effect: no packed pipeline, or the bindless pipeline draws\n");
		}
	}

	// Appends the Hi-Z pyramid timer results of the device's last frame to `hizGpuMs`.
	void AppendHizGPUTimings(const render::Device& device, std::vector<f32>& hizGpuMs)
	{
		for (const render::GPUTiming& timing : device.m_LastFrameGpuTimings)
		{
			if (std::strcmp(timing.m_Name, render::HIZ_GPU_TIMER_NAME) == 0)
			{
				hizGpuMs.push_back(static_cast<f32>(timing.m_Milliseconds));
			}
		}
	}

	// What the stress GPU run measured: the last frame's numbers, the per-frame timings after the warm-up, and the picture.
	struct StressRun
	{
		std::vector<u8> m_Pixels;
		render::FrameStats m_Stats;
		std::vector<f32> m_CpuMs;
		std::vector<f32> m_UploadMs;
		std::vector<f32> m_GPUFrameMs;
		std::vector<f32> m_GPUTimestampMs;
		std::vector<f32> m_HizGPUMs;
		u32 m_DrawCommands = 0;
	};

	// --env: image based lighting and the backdrop. False (after reporting it) when the environment cannot be used.
	bool SetupStressEnvironment(const FormatOptions& options, jobs::JobSystem& jobSystem, render::Renderer& renderer)
	{
		char defaultDir[512];
		render::DefaultShaderDirectory(defaultDir, sizeof defaultDir);
		render::BakedIBL ibl;

		bool isEnvironmentReady =
			BuildEnvironment(options.m_Environment, nullptr, true, options.m_IBLSize, options.m_BackgroundSize, jobSystem, ibl);

		if (isEnvironmentReady)
		{
			isEnvironmentReady = render::SetRendererEnvironment
			(
				renderer,
				ibl,
				options.m_ShaderDirectory ? options.m_ShaderDirectory : defaultDir
			);
		}

		if (!isEnvironmentReady)
		{
			std::fprintf(stderr, "prismlab_render: the environment %s could not be used\n", options.m_Environment);

			return false;
		}

		renderer.m_EnvironmentSettings =
		{
			.m_Yaw = options.m_EnvironmentYaw,
			.m_Exposure = options.m_Exposure,
			.m_BackgroundPeak = options.m_BackgroundPeak,
		};

		return true;
	}

	// --particles N: a fountain of N GPU particles in the middle of the lattice, scaled to its size.
	void SetupStressParticles(
		const FormatOptions& options,
		const render::StressDesc& desc,
		render::Device& device,
		render::Renderer& renderer,
		render::ParticleSystem& particles
	)
	{
		char defaultDir[512];
		render::DefaultShaderDirectory(defaultDir, sizeof defaultDir);
		const render::ParticleDesc particleDesc =
			render::MakeStressParticleDesc(desc.m_InstanceCount, desc.m_Spacing, options.m_ParticleCount);

		if (!render::CreateParticles
			(
				particles,
				device,
				particleDesc,
				options.m_ShaderDirectory ? options.m_ShaderDirectory : defaultDir,
				renderer.m_SampleCount // drawn inside the renderer's forward pass
			))
		{
			std::fprintf(stderr, "prismlab_render: particle shaders not found\n");
		}
		else
		{
			renderer.m_Particles = &particles;
		}
	}

	// Renders the stress scene for the requested frames, collecting the timings after the warm-up into `run`.
	bool RunStressFrames(
		const FormatOptions& options,
		const render::StressDesc& desc,
		f32 aspect,
		render::Device& device,
		render::Renderer& renderer,
		render::StressScene& scene,
		StressRun& run
	)
	{
		std::vector<u8>& rgba = run.m_Pixels;
		render::FrameStats& stats = run.m_Stats;
		bool ok = true;

		for (u32 frame = 0; frame < options.m_FrameCount && ok; ++frame)
		{
			if (options.m_AnimatePercent > 0.0f && frame > 0)
			{
				render::AnimateStressScene(scene, frame, options.m_AnimatePercent);
			}

			const render::StressCameraState camera = render::MakeStressCamera
			(
				desc.m_InstanceCount,
				desc.m_Spacing,
				aspect,
				BENCH_ORBIT_PER_FRAME * static_cast<f32>(frame)
			);

			const render::CullView cull = render::MakeCullView
			(
				camera.m_ViewProjection,
				camera.m_Position,
				camera.m_FarDistance,
				render::PassType::FORWARD
			);

			render::ViewParameters view;
			view.m_ViewProjection = camera.m_ViewProjection;
			view.m_CameraPosition = camera.m_Position;
			render::ComputeCameraAxes
			(
				camera.m_Position,
				{
					.x = 0.0f,
					.y = 0.0f,
					.z = 0.0f,
				},
				view.m_CameraRight,
				view.m_CameraUp
			);

			const bool isLastFrame = frame + 1 == options.m_FrameCount;

			if (isLastFrame)
			{
				BeginCapturedFrame(options);
			}

			ok = render::RenderScene
			(
				renderer,
				scene.m_Meshes,
				scene.m_Materials,
				scene.m_Instances,
				cull,
				view,
				stats,
				isLastFrame ? &rgba : nullptr
			);

			if (isLastFrame)
			{
				EndCapturedFrame(options);
			}

			if (frame >= BENCH_WARMUP_FRAMES || isLastFrame) // a run shorter than the warm-up measures its last frame
			{
				run.m_CpuMs.push_back(stats.m_CpuMs);
				run.m_UploadMs.push_back(stats.m_UploadMs);
				run.m_GPUFrameMs.push_back(stats.m_GpuMs);
				run.m_GPUTimestampMs.push_back(stats.m_GpuTimestampMs);
				run.m_DrawCommands = device.m_DrawCallsThisFrame;
				AppendHizGPUTimings(device, run.m_HizGPUMs);
			}
		}

		return ok;
	}

	// The run's summary lines: the last frame's counters, then the medians and 95th percentiles of the measured frames.
	void PrintStressReport(
		const FormatOptions& options,
		const render::Device& device,
		const render::Renderer& renderer,
		const StressRun& run
	)
	{
		const render::FrameStats& stats = run.m_Stats;
		const std::vector<f32>& cpuMs = run.m_CpuMs;
		const std::vector<f32>& upload = run.m_UploadMs;
		const std::vector<f32>& gpuFrameMs = run.m_GPUFrameMs;
		const std::vector<f32>& gpuTimestampMs = run.m_GPUTimestampMs;
		const std::vector<f32>& hizGpuMs = run.m_HizGPUMs;
		const u32 drawCommands = run.m_DrawCommands;

		std::printf
		(
			"stress %u instances on %s: visible %u, draws %u, triangles %llu, uploaded %u rows (%u KiB) in the last "
			"frame\n",
			options.m_InstanceCount,
			render::GetBackendName(device),
			stats.m_InstancesVisible,
			stats.m_DrawCalls,
			static_cast<unsigned long long>(stats.m_TrianglesSubmitted),
			stats.m_DirtyRowsUploaded,
			stats.m_BytesUploaded / 1024
		);

		std::printf
		(
			"frame graph: %u render pass(es), %u compute pass(es), %llu attachment bytes per frame\n",
			stats.m_RenderPasses,
			stats.m_ComputePasses,
			static_cast<unsigned long long>(stats.m_AttachmentBytes)
		);

		if (renderer.m_Occlusion.m_IsEnabled)
		{
			std::printf
			(
				"occlusion (Hi-Z, two-phase): %u drawn, %u hidden by this frame depth\n",
				stats.m_InstancesVisible,
				stats.m_InstancesOccluded
			);

			// The pyramid build alone (timestamps tier, native Vulkan): median and p95 over the measured frames.
			if (!hizGpuMs.empty())
			{
				std::printf
				(
					"Hi-Z pyramid GPU median %.4f ms, p95 %.4f ms over %zu frames\n",
					Median(hizGpuMs),
					Percentile95(hizGpuMs),
					hizGpuMs.size()
				);
			}
		}

		std::printf
		(
			"median CPU %.3f ms (cull %.3f, sort %.3f, stream %.3f in the last frame), sync+upload %.3f ms, frame wall "
			"time %.3f ms\n",
			Median(cpuMs),
			stats.m_CullMs,
			stats.m_SortMs,
			stats.m_StreamMs,
			Median(upload),
			Median(gpuFrameMs)
		);

		// 0.000 for the GPU on a backend without timestamps.
		std::printf
		(
			"p95 CPU %.3f ms, frame wall time %.3f ms, GPU %.3f ms\n",
			Percentile95(cpuMs),
			Percentile95(gpuFrameMs),
			Percentile95(gpuTimestampMs)
		);

		// GPU time between the first and last command of the frame (timestamps tier); "n/a" without timestamps (SDL GPU).
		if (render::HasTier(device.m_Capabilities, render::DEVICE_TIER_TIMESTAMPS))
		{
			std::printf("median GPU %.3f ms (timestamps), draw commands recorded %u\n", Median(gpuTimestampMs), drawCommands);
		}
		else
		{
			std::printf("median GPU n/a (no timestamps on this backend), draw commands recorded %u\n", drawCommands);
		}

		// Native Vulkan counts barriers and descriptor-set cache hits and misses; SDL GPU leaves them at 0.
		std::printf
		(
			"dispatches %u, barriers %u, descriptor sets reused %u, created %u\n",
			device.m_DispatchesThisFrame,
			device.m_BarriersThisFrame,
			device.m_DescriptorSetCacheHitsThisFrame,
			device.m_DescriptorSetCacheMissesThisFrame
		);
	}

	// True when the run has no --env, or its environment was set up (SetupStressEnvironment).
	bool IsStressEnvironmentUsed(const FormatOptions& options, jobs::JobSystem& jobSystem, render::Renderer& renderer)
	{
		if (!options.m_HasEnvironment)
		{
			return true;
		}

		return SetupStressEnvironment(options, jobSystem, renderer);
	}

	// The screenshot of the last frame (down-sampled when rendered with supersampling) as a PNG; false when it cannot be saved.
	bool SaveStressScreenshot(const FormatOptions& options, std::vector<u8>& rgba)
	{
		if (options.m_Supersample > 1)
		{
			rgba = DownsamplePicture(rgba, options.m_Width, options.m_Height, options.m_Supersample);
		}

		const bool ok = render::gputest::SavePNG(options.m_ScreenshotPath, rgba, options.m_Width, options.m_Height);

		if (ok)
		{
			std::printf("screenshot %s\n", options.m_ScreenshotPath);
		}

		return ok;
	}

	// The options of a stress run: a showcase (--models) with no --env of its own is lit by the studio environment when
	// Assets/studio.exr is found, unless --no-env says otherwise; a plain stress scene keeps the directional light.
	FormatOptions WithDefaultShowcaseEnvironment(const FormatOptions& requested)
	{
		FormatOptions options = requested;
		const bool isShowcaseWithoutChoice =
			options.m_Models != nullptr && !options.m_HasEnvironment && !options.m_IsEnvironmentOff;

		std::string studioPath;
		bool hasStudio = false;

		if (isShowcaseWithoutChoice)
		{
			hasStudio = render::FindStudioEnvironment(studioPath);
		}

		if (hasStudio)
		{
			options.m_HasEnvironment = true;
			options.m_IsEnvironmentDefault = true;
		}

		return options;
	}

	// Prints how many particles were alive in the last frame and frees the fountain, when the run had one.
	void ReportAndDestroyParticles(const FormatOptions& options, render::Renderer& renderer, render::ParticleSystem& particles)
	{
		if (renderer.m_Particles == nullptr)
		{
			return;
		}

		std::printf
		(
			"particles: %u of %u alive in the last frame\n",
			render::ParticleLiveCount(particles),
			options.m_ParticleCount
		);

		render::DestroyParticles(particles);
		renderer.m_Particles = nullptr;
	}

	// --occlusion on with --msaa above 1: the Hi-Z pyramid then reads the depth resolved with MAX (Renderer::m_Occlusion),
	// which only native Vulkan devices with Capabilities::m_SupportsDepthResolveMax have. Elsewhere the renderer would drop
	// the occlusion culling the run is meant to measure, so the run is refused: 2 (a usage error), otherwise 0. The count is
	// the one the renderer will take (ChooseSampleCount, as CreateRenderer does): a device that gives one sample for the
	// request culls with occlusion as asked.
	int CheckOcclusionSampleCount(const FormatOptions& options, const render::Device& device)
	{
		const render::Capabilities& caps = device.m_Capabilities;
		const u32 sampleCount = render::ChooseSampleCount(options.m_SampleCount, caps.m_AttachmentSampleCounts);
		const bool isMultisampleWithOcclusion = options.m_IsOcclusionOn && sampleCount > render::SINGLE_SAMPLE;

		if (!isMultisampleWithOcclusion || caps.m_SupportsDepthResolveMax)
		{
			return 0;
		}

		constexpr const char* MESSAGE = "prismlab_render: --occlusion on --msaa %u: no MAX depth resolve on %s\n";
		std::fprintf(stderr, MESSAGE, sampleCount, render::GetBackendName(device));

		return 2;
	}

	int RunStressGPU(const FormatOptions& requested)
	{
		const FormatOptions options = WithDefaultShowcaseEnvironment(requested);
		render::Device device;
		render::ShaderBlobs blobs;

		if (const int code = OpenDeviceAndShaders(options, device, blobs))
		{
			return code;
		}

		if (const int code = CheckOcclusionSampleCount(options, device))
		{
			render::DestroyDevice(device);

			return code;
		}

		const render::StressDesc desc = MakeStressDesc(options);
		const f32 aspect = static_cast<f32>(options.m_Width) / static_cast<f32>(options.m_Height);
		render::StressScene scene;

		jobs::JobSystem jobSystem(TOOL_WORKER_COUNT);

		if (const int code = MakeSceneForRun(options, device, jobSystem, scene, desc, aspect))
		{
			render::DestroyStressScene(scene);
			render::DestroyDevice(device);

			return code;
		}

		render::Renderer renderer;

		if (!render::CreateRenderer
			(
				renderer,
				device,
				options.m_Width * options.m_Supersample,
				options.m_Height * options.m_Supersample,
				blobs,
				{ .m_Jobs = &jobSystem },
				options.m_SampleCount
			))
		{
			render::DestroyStressScene(scene);
			render::DestroyDevice(device);

			return 1;
		}

		ConfigureStressCullMode(renderer, device, options);

		const bool isEnvironmentUsed = IsStressEnvironmentUsed(options, jobSystem, renderer);

		// a default environment that cannot be used leaves the directional light; one the user asked for is an error
		if (!isEnvironmentUsed && !options.m_IsEnvironmentDefault)
		{
			render::DestroyRenderer(renderer);
			render::DestroyStressScene(scene);
			render::DestroyDevice(device);

			return 1;
		}

		render::ParticleSystem particles;

		if (options.m_ParticleCount != 0) // a zero-capacity fountain would build kernels and fail on empty buffers
		{
			SetupStressParticles(options, desc, device, renderer, particles);
		}

		StressRun run;
		bool ok = RunStressFrames(options, desc, aspect, device, renderer, scene, run);

		if (ok && options.m_PrintFrameGraph)
		{
			std::printf("%s", render::DescribeFrameGraph(renderer.m_FrameGraph).c_str());
		}

		if (ok)
		{
			PrintStressReport(options, device, renderer, run);

			if (options.m_ScreenshotPath != nullptr)
			{
				ok = SaveStressScreenshot(options, run.m_Pixels);
			}
		}

		ReportAndDestroyParticles(options, renderer, particles);
		ok = IsDeviceRunClean(device) && ok;
		render::DestroyRenderer(renderer);
		render::DestroyStressScene(scene);
		render::DestroyDevice(device);

		return ok ? 0 : 1;
	}

	// The argument errors found before any work: exit code 2 with a message, or 0.
	int CheckUsage(const FormatOptions& options)
	{
		const bool isSquarePicture = options.m_ViewerModel != nullptr || options.m_PreviewPath != nullptr;

		if (isSquarePicture && options.m_HasRectangularSize)
		{
			std::fprintf
			(
				stderr,
				"prismlab_render: --size %ux%u: the pictures of --viewer and --preview are square; give one number\n",
				options.m_Width,
				options.m_Height
			);

			return 2;
		}

		if (options.m_HasUnknownOption)
		{
			std::fprintf(stderr, "prismlab_render: usage error; the options are listed in Docs/RUNNING.md\n");

			return 2;
		}

		const bool hasOtherOutput = options.m_ScreenshotPath != nullptr || options.m_IsBenchmark;

		if (options.m_TurntableDirectory != nullptr && hasOtherOutput)
		{
			std::fprintf(stderr, "prismlab_render: --turntable cannot be used with --screenshot or --bench\n");

			return 2;
		}

		if (options.m_TurntableDirectory != nullptr && options.m_ViewerModel == nullptr)
		{
			std::fprintf(stderr, "prismlab_render: --turntable needs --viewer with the model to turn\n");

			return 2;
		}

		if (options.m_HasBadInstanceCount)
		{
			std::fprintf(stderr, "prismlab_render: --instances must be a number from 0 to %u\n", MAX_INSTANCE_COUNT);

			return 2;
		}

		if (options.m_MeshCount > render::MAX_MESHES)
		{
			std::fprintf(stderr, "prismlab_render: --meshes must be at most %u\n", render::MAX_MESHES);

			return 2;
		}

		if (options.m_MaterialVariants > render::MAX_MATERIALS)
		{
			std::fprintf(stderr, "prismlab_render: --material-variants must be at most %u\n", render::MAX_MATERIALS);

			return 2;
		}

		if (options.m_WasMeshesSpecified && options.m_Models != nullptr)
		{
			std::fprintf(stderr, "prismlab_render: --meshes cannot be used with --models\n");

			return 2;
		}

		return 0;
	}

	// --caps: prints the capabilities of the device; exit code 0, or EXIT_SKIPPED without a device.
	int RunCapabilities(const FormatOptions& options)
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

			return EXIT_SKIPPED;
		}

		PrintCapabilities(device);
		render::DestroyDevice(device);

		return 0;
	}

	// The golden runs: true, with their exit code in `code`, when the command line asks for one.
	bool TryRunGoldenMode(const FormatOptions& options, int& code)
	{
		if (options.m_GoldenPath != nullptr)
		{
			code = RunGoldenCheck(options);

			return true;
		}

		if (options.m_ViewerLightsGoldenPath != nullptr)
		{
			code = RunViewerLightsGolden(options);

			return true;
		}

		if (options.m_ViewerAlphaGoldenPath != nullptr)
		{
			code = RunViewerSceneGolden
			(
				options,
				"alpha-blend",
				options.m_ViewerAlphaGoldenPath,
				ALPHA_GOLDEN_YAW,
				ALPHA_GOLDEN_PITCH,
				"sun"
			);

			return true;
		}

		if (options.m_ViewerNormalGoldenPath != nullptr)
		{
			code = RunViewerNormalMapGolden(options);

			return true;
		}

		if (options.m_ViewerCoatGoldenPath != nullptr)
		{
			code = RunViewerSceneGolden
			(
				options,
				"clearcoat-transform",
				options.m_ViewerCoatGoldenPath,
				COAT_GOLDEN_YAW,
				COAT_GOLDEN_PITCH,
				"sun"
			);

			return true;
		}

		if (options.m_ViewerGoldenPath != nullptr)
		{
			code = RunViewerGolden(options);

			return true;
		}

		if (options.m_ViewerStudioGoldenPath != nullptr)
		{
			code = RunViewerStudioGolden(options);

			return true;
		}

		return false;
	}

	// --scene stress: the GPU path, or with --bench (and no --screenshot) the CPU benchmark, which opens no device and so
	// refuses an option of the GPU path (`gpuOnlyOption`) instead of silently dropping it.
	int RunStressScene(const FormatOptions& options, const char* gpuOnlyOption)
	{
		if (!options.m_IsBenchmark || options.m_ScreenshotPath != nullptr)
		{
			return RunStressGPU(options);
		}

		if (gpuOnlyOption != nullptr)
		{
			std::fprintf
			(
				stderr,
				"prismlab_render: --scene stress --bench is the CPU benchmark (no GPU device) and cannot use %s; "
				"add --screenshot out.png for the GPU path, or drop the option\n",
				gpuOnlyOption
			);

			return 2;
		}

		return RunStressBench(options);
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
				SDL_Log("prismlab_render: --stdout-file: cannot open %s: %s", argv[i + 1], std::strerror(errno));

				return false;
			}

			// both write to one file, unbuffered so that neither overtakes the other
			std::setvbuf(stdout, nullptr, _IONBF, 0);

			if (DuplicateStdoutToStderr() != 0)
			{
				SDL_Log("prismlab_render: --stdout-file: messages stay on stderr: %s", std::strerror(errno));
			}
		}

		return true;
	}

	// The mode the options select: capabilities, a golden check, the IBL benchmark, the viewer, a preview or the stress scene.
	int RunMode(const FormatOptions& options, int argc, char** argv)
	{
		if (options.m_PrintCapabilities)
		{
			return RunCapabilities(options);
		}

		int goldenCode = 0;

		if (TryRunGoldenMode(options, goldenCode))
		{
			return goldenCode;
		}

		if (options.m_IsIBLBenchmark)
		{
			return RunIBLBench(options);
		}

		if (options.m_ViewerModel != nullptr)
		{
			if (options.m_IsBenchmark)
			{
				const int benchExit = RunViewerBench(options);

				return benchExit;
			}

			const int viewerExit = RunViewer(options);

			return viewerExit;
		}

		if (options.m_PreviewPath != nullptr)
		{
			return RunPreview(options, options.m_PreviewPath);
		}

		if (IsStressSceneRequested(options))
		{
			return RunStressScene(options, FirstGPUOnlyStressOption(argc, argv));
		}

		std::fprintf
		(
			stderr,
			"usage: prismlab_render --caps | --preview out.png | --golden-check g.png [--write] | --scene stress "
			"[--instances N] [--meshes N] [--frames F] [--bench|--screenshot out.png]\n"
		);

		return 2;
	}
} // namespace

int RunTool(int argc, char** argv)
{
	FormatOptions options = ParseOptions(argc, argv);

	if (const int usageError = CheckUsage(options); usageError != 0)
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
				"prismlab_render: --renderdoc-capture: %s (%s; PRISMLAB_RENDERDOC_LIBRARY names another)\n",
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
			"prismlab_render: --renderdoc-capture captured no frame: it takes the --screenshot picture of --viewer or the last "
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
