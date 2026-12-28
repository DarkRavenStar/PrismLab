// Source/Render/Tools/RenderToolParts.h
// What the .cpp files of PrismLabRender share: the command line options, the exit code of a skipped run, and the
// functions one of these files calls in another.
// Who calls it: RenderTool.cpp, RenderToolOptions.cpp, RenderToolGolden.cpp, RenderToolViewer.cpp, RenderToolStress.cpp.

#pragma once

#include <string>
#include <vector>

#include "GPUTestSupport.h"

#include "Core/BasicTypes.h"
#include "Jobs/JobSystem.h"
#include "Render/Device.h"
#include "Render/IBL.h"
#include "Render/MaterialPreview.h"
#include "Render/ModelViewer.h"
#include "Render/RenderDocCapture.h"
#include "Render/Renderer.h"

namespace render_tool
{
	constexpr int EXIT_SKIPPED = render::gputest::EXIT_SKIPPED; // CTest SKIP_RETURN_CODE
	constexpr u32 TOOL_WORKER_COUNT = 2; // workers of the tool's own job system

	// The benchmarks of the viewer and of the stress scene.
	constexpr u32 BENCH_WARMUP_FRAMES = 3;
	// radians; the visible set changes a little every frame
	constexpr f32 BENCH_ORBIT_PER_FRAME = 0.01f;

	// The visible backdrop of a showcase picture: the source seen directly, so its cube is larger than the lighting's (an equirectangular
	// file of 2048 pixels across has about 512 per cube face; 1024 keeps every pixel of it and lets the sampler interpolate).
	constexpr u32 SHOWCASE_BACKGROUND_CUBE_SIZE = 1024;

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
		// --env: "studio" (the bundled Assets/Studio.exr), "sky" or a .hdr / .exr file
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

	// --actual-dir: where golden checks save the image they rendered ("" = only on failure, next to the golden)
	extern std::string g_ActualDirectory;

	// What the viewer benchmark collects.
	struct ViewerBenchRun
	{
		std::vector<render::ViewerFrameCost> m_Frames; // the measured frames, warm-up left out
		u32 m_InstanceCount = 0;
		render::FrameStats m_FrameDataStats;
	};

	// The command line (RenderToolOptions.cpp).
	render::MeshShape ParseShape(const std::string& name);

	const char* FirstGPUOnlyStressOption(int argc, char** argv);

	FormatOptions ParseOptions(int argc, char** argv);

	int CheckUsage(const FormatOptions& options);

	// Device, shaders, captured frame and the verdict of a run (RenderTool.cpp).
	void BeginCapturedFrame(const FormatOptions& options);

	void EndCapturedFrame(const FormatOptions& options);

	bool IsDeviceRunClean(const render::Device& device);

	int ReportMissingShaders(const FormatOptions& options);

	int OpenDeviceAndShaders(const FormatOptions& options, render::Device& device, render::ShaderBlobs& blobs);

	// The preview and the golden pictures (RenderToolGolden.cpp).
	int RunPreview(const FormatOptions& options, const char* outputPath);

	bool TryRunGoldenMode(const FormatOptions& options, int& code);

	// The Model Viewer, its environment and the benchmarks of both (RenderToolViewer.cpp).
	bool BuildEnvironment
	(
		const char* name,
		const char* searchDirectory,
		bool isShowcase,
		u32 iblSize,
		u32 backgroundSize,
		jobs::JobSystem& jobSystem,
		render::BakedIBL& ibl
	);

	int RenderViewer
	(
		const FormatOptions& options,
		const char* modelName,
		const char* environment,
		u32 size,
		std::vector<u8>& rgba,
		std::string& backend,
		ViewerBenchRun* benchmark = nullptr
	);

	int RunViewer(const FormatOptions& options);

	int RunViewerBench(const FormatOptions& options);

	int RunIBLBench(const FormatOptions& options);

	// The stress scene and the timing statistics (RenderToolStress.cpp).
	f32 Median(std::vector<f32> values);

	f32 Percentile95(std::vector<f32> values);

	int RunStressScene(const FormatOptions& options, const char* gpuOnlyOption);
} // namespace render_tool
