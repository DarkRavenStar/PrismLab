// Source/Render/Tools/RenderToolOptions.cpp
// Reads the command line of PrismLabRender into FormatOptions and refuses what it cannot run.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include "Render/Device.h"
#include "Render/ImageDecode.h"
#include "Render/MaterialPreview.h"
#include "Render/Renderer.h"
#include "Render/Tools/RenderToolParts.h"

namespace
{
	constexpr u32 MAX_INSTANCE_COUNT = 1000000; // the largest scene --instances may ask for
	// the largest value of the other count options (--particles, --meshes, --material-variants, --frames)
	constexpr u32 MAX_COUNT_OPTION = 1u << 20;
	// the largest --lods (levels per primitive of an imported model)
	constexpr u32 MAX_LOD_COUNT_OPTION = 16;
	// the largest side of --size, --ibl-size, --background-size and --shadow-size: no desktop GPU creates a larger texture
	constexpr u32 MAX_SIZE_OPTION = render::MAX_DECODED_IMAGE_SIDE;
	constexpr u32 MAX_SUPERSAMPLE = 4; // --supersample: 4 x 4 samples per pixel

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

	// An unknown option, or one without its value: reported here, and the run ends with exit code 2 (RunTool).
	void ReportUnknownOption(render_tool::FormatOptions& options, const std::string& arg)
	{
		std::fprintf(stderr, "PrismLabRender: unknown or incomplete option %s\n", arg.c_str());
		options.m_HasUnknownOption = true;
	}

	// A value an option does not take: reported here, and the run ends with exit code 2 like an unknown option.
	void ReportBadValue(render_tool::FormatOptions& options, const std::string& arg, const char* value, const char* expected)
	{
		std::fprintf(stderr, "PrismLabRender: %s %s: expected %s\n", arg.c_str(), value, expected);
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
	void ParseStressPathOption(render_tool::FormatOptions& options, const std::string& arg, const char* value)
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
	bool ParseFlagOption(render_tool::FormatOptions& options, const std::string& arg)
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
	bool ParseGoldenPathOption(render_tool::FormatOptions& options, const std::string& arg, const char* value)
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
	bool ParseStringOption(render_tool::FormatOptions& options, const std::string& arg, const char* value)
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
			render_tool::g_ActualDirectory = value;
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
	void SetCountOption(render_tool::FormatOptions& options, const std::string& arg, const char* value, u32 maximum, u32& count)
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
	void SetNumberOption(render_tool::FormatOptions& options, const std::string& arg, const char* value, f32& number)
	{
		if (!ParseFiniteNumber(value, number))
		{
			ReportBadValue(options, arg, value, "a number");
		}
	}

	// The options whose value is a count or a size.
	bool ParseCountOption(render_tool::FormatOptions& options, const std::string& arg, const char* value)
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
	void ParseHDRFormatOption(render_tool::FormatOptions& options, const std::string& arg, const char* value)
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
	bool ParseNumberOption(render_tool::FormatOptions& options, const std::string& arg, const char* value)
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
	bool ParseSampleCountOption(render_tool::FormatOptions& options, const std::string& arg, const char* value)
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
	bool ParseValueOption(render_tool::FormatOptions& options, const std::string& arg, const char* value)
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

	// True when argument `index` is followed by an argument that is not itself an option.
	bool HasOptionValue(int argc, char** argv, int index)
	{
		if (index + 1 >= argc)
		{
			return false;
		}

		return std::strncmp(argv[index + 1], "--", 2) != 0;
	}
} // namespace

namespace render_tool
{
	// --actual-dir: where golden checks save the image they rendered ("" = only on failure, next to the golden)
	std::string g_ActualDirectory;

	render::MeshShape ParseShape(const std::string& name)
	{
		render::MeshShape shape = render::MeshShape::SPHERE;
		FindShape(name, shape); // an unknown name was refused when the option was read (--shape)

		return shape;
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

	// The argument errors found before any work: exit code 2 with a message, or 0.
	int CheckUsage(const FormatOptions& options)
	{
		const bool isSquarePicture = options.m_ViewerModel != nullptr || options.m_PreviewPath != nullptr;

		if (isSquarePicture && options.m_HasRectangularSize)
		{
			std::fprintf
			(
				stderr,
				"PrismLabRender: --size %ux%u: the pictures of --viewer and --preview are square; give one number\n",
				options.m_Width,
				options.m_Height
			);

			return 2;
		}

		if (options.m_HasUnknownOption)
		{
			std::fprintf(stderr, "PrismLabRender: usage error; the options are listed in Docs/RUNNING.md\n");

			return 2;
		}

		const bool hasOtherOutput = options.m_ScreenshotPath != nullptr || options.m_IsBenchmark;

		if (options.m_TurntableDirectory != nullptr && hasOtherOutput)
		{
			std::fprintf(stderr, "PrismLabRender: --turntable cannot be used with --screenshot or --bench\n");

			return 2;
		}

		if (options.m_TurntableDirectory != nullptr && options.m_ViewerModel == nullptr)
		{
			std::fprintf(stderr, "PrismLabRender: --turntable needs --viewer with the model to turn\n");

			return 2;
		}

		if (options.m_HasBadInstanceCount)
		{
			std::fprintf(stderr, "PrismLabRender: --instances must be a number from 0 to %u\n", MAX_INSTANCE_COUNT);

			return 2;
		}

		if (options.m_MeshCount > render::MAX_MESHES)
		{
			std::fprintf(stderr, "PrismLabRender: --meshes must be at most %u\n", render::MAX_MESHES);

			return 2;
		}

		if (options.m_MaterialVariants > render::MAX_MATERIALS)
		{
			std::fprintf(stderr, "PrismLabRender: --material-variants must be at most %u\n", render::MAX_MATERIALS);

			return 2;
		}

		if (options.m_WasMeshesSpecified && options.m_Models != nullptr)
		{
			std::fprintf(stderr, "PrismLabRender: --meshes cannot be used with --models\n");

			return 2;
		}

		return 0;
	}
} // namespace render_tool
