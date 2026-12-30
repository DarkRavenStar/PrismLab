// Source/Editor/Tests/SharedGPUTest.cpp
// The editor's three GPU panels (model viewer, stress picture, material preview) on one EditorGPU, off screen.
//
// Test case SharedDeviceDrawsTheSamePicturesAsDevicesOfTheirOwn:
//   - Updating all three frame by frame creates one GPU device, counted from the renderer's own device log lines.
//   - Each picture is byte-equal to the one the panel draws on a device to itself.
//
// Device and size test cases:
//   - AFailedDeviceCreationLeavesEveryPanelOnItsFallback: the renderer really fails to create the device.
//     The cause is an unknown backend name. Every panel keeps its fallback and none tries again.
//   - StressPictureFollowsTheAreaItIsShownAt: the stress picture follows the size it is shown at, once that size settles.
//     The sizes are a 1280 x 720 area, then a 4K one.
//   - NativeVulkanStressPanelResizesAndRecreatesUnderValidation: the same under native Vulkan with the validation layer.
//
// Content test cases:
//   - TheBundledHelmetRendersInTheBundledCourtyard: a bundled model and OpenEXR environment picked in the viewer are drawn.
//   - AModelLoadedInsideTheFrameUsesTheTextureCache: that load takes the fastest preset.
//     It writes the cache folder and reads it back.
//   - TheParticlesAndTheBloomControlsChangeTheirPictures: the panels' particle and bloom choices reach their pictures.
//   - AModelLoadedInsideTheFrameEncodesItsTexturesOnTheWorkers: a model loaded with no background load.
//     Such loads are tours, demos and captures. It gives its texture encode to the editor's job system.
//
// No window: the SDL_Renderer that takes the textures is a software renderer on a surface.
//
// USAGE: PrismLabEditorGPUTests [doctest options]
//   - With the environment variable PRISMLAB_GPU_TEST_PICTURE_FOLDER set to a folder:
//     the three pictures of the shared run are saved there as .bmp.
//   - Exit code 0 passed, 1 failed, 77 skipped.
//     Skipped means no video or GPU device, no compiled shaders or no DXC, or a test marked skipped.

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "SDL3/SDL.h"
#include "doctest/doctest.h"

#include "Core/BasicTypes.h"
#include "Core/Log.h"
#include "Editor/BundledModel.h"
#include "Editor/Document.h"
#include "Editor/EditorGPU.h"
#include "Editor/FileHandling.h"
#include "Editor/ModelViewerGPU.h"
#include "Editor/ModelViewerPanel.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/OutlinerPanel.h"
#include "Editor/StressGPU.h"
#include "Jobs/JobSystem.h"
#include "Material/NodeCatalog.h"
#include "Material/ShaderService.h"
#include "Platform/ProcessNumber.h"
#include "Reflect/Registry.h"
#include "Render/IBL.h"
#include "Render/Lights.h"
#include "Render/TextureUpload.h"
#include "Render/Vulkan/VulkanPresentation.h"
#include "Test/TestSkip.h"

namespace
{
	constexpr u32 TEST_WORKER_COUNT = 3;
	// a folder to save the pictures of the shared run in (unset: not saved)
	constexpr const char* PICTURE_FOLDER_ENVIRONMENT = "PRISMLAB_GPU_TEST_PICTURE_FOLDER";
	// render::DeviceDesc::m_Backend names this is not one of: render::CreateDevice refuses it before it touches any GPU
	constexpr const char* UNKNOWN_BACKEND_NAME = "no-such-backend";
	constexpr int MAXIMUM_FRAME_COUNT = 4000; // for the stress picture, which never comes on a machine without a device
	// How long a test waits for background work (a model load, a material compile). A time, not a frame count: a debug build
	// on a busy machine needs many times what an idle one does. Only a failing test waits this long.
	constexpr u64 BACKGROUND_WORK_TIMEOUT_MILLISECONDS = 120 * 1000;
	constexpr u32 REPLACED_VERSION_COUNT = 40; // more than the compile threads finish in as many frames
	constexpr u32 RESIZE_FRAME_LIMIT = 60; // a new panel size settles in fewer frames
	constexpr u32 FRAME_PAUSE_MILLISECONDS = 5;
	constexpr int FAILED_DEVICE_FRAME_COUNT = 3;
	constexpr f32 STRESS_ORBIT_ANGLE = 0.5f; // radians; fixed, so every run draws the same view
	// The areas the resize run shows the stress picture in: 720p, then 4K UHD (the largest it renders 1:1).
	constexpr editor::StressPictureSize STRESS_AREA_720P = { .m_Width = 1280, .m_Height = 720 };
	constexpr editor::StressPictureSize STRESS_AREA_4K = { .m_Width = 3840, .m_Height = 2160 };
	// frames a new size may take to settle (render::PANEL_RENDER_SETTLE_FRAMES) plus the picture after it
	constexpr int STRESS_RESIZE_FRAME_COUNT = 16;
	// frames of the fixed 1/60 s particle step: enough for the fountain to have risen
	constexpr int PARTICLE_FRAME_COUNT = 90;
	constexpr f32 STRONG_BLOOM_INTENSITY = 1.0f;
	// pixels per side: neither the Model Viewer's nor the preview's default size
	constexpr u32 RESIZED_PICTURE_SIDE = 384;

	constexpr u32 MODEL_VIEWER_BIT = 1u << 0;
	constexpr u32 STRESS_BIT = 1u << 1;
	constexpr u32 PREVIEW_BIT = 1u << 2;
	constexpr u32 ALL_PANEL_BITS = MODEL_VIEWER_BIT | STRESS_BIT | PREVIEW_BIT;

	// devices the renderer reported creating, either backend
	std::atomic<u32> g_LoggedDeviceCount
	{
		0,
	};

	// Sets an environment variable for the scope and puts the earlier value (or its absence) back after it.
	struct ScopedEnvironmentVariable
	{
		const char* m_Name;
		std::string m_PreviousValue;
		bool m_HadValue;

		ScopedEnvironmentVariable(const char* name, const char* value)
			: m_Name(name)
		{
			const char* previous = SDL_getenv(name);
			m_HadValue = previous != nullptr;

			if (m_HadValue)
			{
				m_PreviousValue = previous;
			}

			SDL_setenv_unsafe(name, value, 1);
		}

		~ScopedEnvironmentVariable()
		{
			if (m_HadValue)
			{
				SDL_setenv_unsafe(m_Name, m_PreviousValue.c_str(), 1);
			}
			else
			{
				SDL_unsetenv_unsafe(m_Name);
			}
		}

		ScopedEnvironmentVariable(const ScopedEnvironmentVariable&) = delete;
		ScopedEnvironmentVariable& operator=(const ScopedEnvironmentVariable&) = delete;
	};

	// A name in the system temp folder that only this process uses, so that two runs of the tests at once do not share it.
	std::filesystem::path OwnTemporaryPath(const char* name)
	{
		const std::string process = std::to_string(platform::CurrentProcessNumber());

		return std::filesystem::temp_directory_path() / ("prismlab_" + process + "_" + name);
	}

	// Such a file or folder, removed at the end of the scope, also when a REQUIRE throws.
	struct ScopedTemporaryPath
	{
		std::filesystem::path m_Path;

		explicit ScopedTemporaryPath(const char* name)
			: m_Path(OwnTemporaryPath(name)) {}

		~ScopedTemporaryPath()
		{
			std::error_code ignored;
			std::filesystem::remove_all(m_Path, ignored);
		}

		ScopedTemporaryPath(const ScopedTemporaryPath&) = delete;
		ScopedTemporaryPath& operator=(const ScopedTemporaryPath&) = delete;
	};

	// Shuts the viewer and then the device down at the end of the scope, also when a REQUIRE throws: the jobs of a load in
	// flight point at the viewer. Declare it after everything the frames use, so that it runs first.
	struct ScopedViewerShutdown
	{
		editor::ModelViewerGPU& m_ModelViewerGpu;
		editor::EditorGPU& m_EditorGpu;
		jobs::JobSystem* m_Jobs;

		ScopedViewerShutdown(editor::ModelViewerGPU& modelViewerGpu, editor::EditorGPU& editorGpu, jobs::JobSystem* jobs)
			: m_ModelViewerGpu(modelViewerGpu)
			, m_EditorGpu(editorGpu)
			, m_Jobs(jobs)
		{
		}

		~ScopedViewerShutdown()
		{
			editor::DestroyModelViewerGPU(m_ModelViewerGpu, m_EditorGpu, m_Jobs);
			editor::DestroyEditorGPU(m_EditorGpu);
		}

		ScopedViewerShutdown(const ScopedViewerShutdown&) = delete;
		ScopedViewerShutdown& operator=(const ScopedViewerShutdown&) = delete;
	};

	// Runs `frame` until `isReached` or BACKGROUND_WORK_TIMEOUT_MILLISECONDS have passed; the caller checks which it was.
	template <typename Frame, typename Condition>
	void RunFramesUntil(const Frame& frame, const Condition& isReached)
	{
		const u64 deadline = SDL_GetTicks() + BACKGROUND_WORK_TIMEOUT_MILLISECONDS;

		while (!isReached() && SDL_GetTicks() < deadline)
		{
			frame();
		}
	}

	void CountDevicesLogSink(void*, core::LogLevel, const char* message)
	{
		if (std::strstr(message, "render: native Vulkan on ") != nullptr ||
			std::strstr(message, "render: GPU device on ") != nullptr)
		{
			g_LoggedDeviceCount.fetch_add(1);
		}

		std::printf("%s\n", message);
	}

	// One doctest check that names what it checks: the message is printed with a failure.
	void Check(bool isTrue, const char* what)
	{
		CHECK_MESSAGE(isTrue, what);
	}

	// What every run draws from.
	struct SharedInputs
	{
		jobs::JobSystem* m_Jobs = nullptr;
		SDL_Renderer* m_Renderer = nullptr;
		const editor::MaterialResult* m_Material = nullptr;
	};

	// The state EditorHostPictures.cpp keeps for the three panels.
	struct Panels
	{
		editor::ModelViewerGPU m_ModelViewerGpu;
		editor::ModelViewerPanel m_ModelViewer;
		editor::StressGPU m_StressGPU;
		editor::StressPanel m_Stress;
		editor::StressPictureSize m_StressRequest; // 0 x 0: the default size
		render::EditorPreview m_Preview;
		u32 m_PreviewSide = 0; // pixels per side of the preview's panel; 0: unknown, so the default size
		// What the preview's last update said about its shader.
		render::MaterialProgramState m_PreviewState = render::MaterialProgramState::EMPTY;
		const std::string* m_PreviewError = nullptr;
	};

	struct PanelPictures
	{
		std::vector<u8> m_ModelViewer;
		std::vector<u8> m_Stress;
		std::vector<u8> m_Preview;
	};

	void PreparePanels(Panels& panels)
	{
		// the viewer compiles through the shader service too
		panels.m_ModelViewer.m_Request.m_UsesGraphMaterial = true;
		panels.m_ModelViewer.m_Request.m_IsOrbiting = false;
		panels.m_Stress.m_InstanceCountIndex = 0;
		panels.m_Stress.m_OrbitAngle = STRESS_ORBIT_ANGLE;
		editor::RebuildStressScene(panels.m_Stress);
	}

	// One application frame of the panels named in `panelBits`, in the order EditorHostPictures.cpp updates them.
	void UpdatePanels(Panels& panels, editor::EditorGPU& editorGpu, const SharedInputs& inputs, u32 panelBits)
	{
		if ((panelBits & MODEL_VIEWER_BIT) != 0)
		{
			editor::UpdateModelViewerGPU
			(
				panels.m_ModelViewerGpu,
				editorGpu,
				inputs.m_Renderer,
				panels.m_ModelViewer,
				inputs.m_Material
			);
		}

		if ((panelBits & STRESS_BIT) != 0)
		{
			editor::UpdateStressGPU(panels.m_StressGPU, editorGpu, inputs.m_Renderer, panels.m_Stress, panels.m_StressRequest);
		}

		if ((panelBits & PREVIEW_BIT) != 0)
		{
			render::EditorPreviewInput previewInput;
			previewInput.m_Version = inputs.m_Material->m_Version;
			previewInput.m_Hlsl = &inputs.m_Material->m_Hlsl;
			previewInput.m_Parameters = &inputs.m_Material->m_Parameters;
			previewInput.m_ParameterPlaces = &inputs.m_Material->m_ParameterPlaces;
			previewInput.m_TargetWidth = panels.m_PreviewSide;
			previewInput.m_TargetHeight = panels.m_PreviewSide;
			editor::UpdateEditorPreviewGPU
			(
				editorGpu,
				panels.m_Preview,
				inputs.m_Renderer,
				previewInput,
				panels.m_PreviewState,
				panels.m_PreviewError
			);
		}
	}

	// True when every panel of `panelBits` shows its final picture (the viewer's with the compiled material graph).
	bool AreDrawn(const Panels& panels, u32 panelBits)
	{
		const bool isViewerDrawn = panels.m_ModelViewerGpu.m_HasPicture &&
			panels.m_ModelViewerGpu.m_Viewer.m_GraphCompile.m_State == render::MaterialProgramState::READY;

		return ((panelBits & MODEL_VIEWER_BIT) == 0 || isViewerDrawn) &&
			((panelBits & STRESS_BIT) == 0 || panels.m_StressGPU.m_PictureCount > 0) &&
			((panelBits & PREVIEW_BIT) == 0 || panels.m_Preview.m_RenderCount > 0);
	}

	// The order of the editor's shutdown: the panels, then the shader service and the device.
	void DestroyPanels(Panels& panels, editor::EditorGPU& editorGpu)
	{
		editor::DestroyModelViewerGPU(panels.m_ModelViewerGpu, editorGpu);
		editor::DestroyStressGPU(panels.m_StressGPU, editorGpu);
		editor::DestroyStressPanel(panels.m_Stress);
		render::DestroyEditorPreview(panels.m_Preview);
		editor::DestroyEditorGPU(editorGpu);
	}

	// After a reset of the window renderer no old texture can be drawn or written again: every panel needs a new one. The mark
	// on the old textures tells them from new ones (a new texture can get the address of an old one).
	void RunRendererReset(const SharedInputs& inputs)
	{
		constexpr u8 OLD_TEXTURE_ALPHA = 7;
		const std::unique_ptr<Panels> panels = std::make_unique<Panels>();
		editor::EditorGPU editorGpu;
		editorGpu.m_Context.m_Jobs = inputs.m_Jobs;
		PreparePanels(*panels);
		panels->m_Stress.m_IsRunning = false; // a stopped panel keeps an unchanged picture

		const auto drawFrame = [&]()
		{
			UpdatePanels(*panels, editorGpu, inputs, ALL_PANEL_BITS);
		};

		RunFramesUntil
		(
			drawFrame,
			[&]() { return AreDrawn(*panels, ALL_PANEL_BITS); }
		);

		REQUIRE(AreDrawn(*panels, ALL_PANEL_BITS));

		SDL_Texture* const* const textures[] =
		{
			&panels->m_ModelViewerGpu.m_Texture,
			&panels->m_StressGPU.m_Texture,
			&panels->m_Preview.m_Texture,
		};

		for (SDL_Texture* const* texture : textures)
		{
			REQUIRE(*texture != nullptr);
			REQUIRE(SDL_SetTextureAlphaMod(*texture, OLD_TEXTURE_ALPHA));
		}

		editor::InvalidateModelViewerPicture(panels->m_ModelViewerGpu);
		editor::InvalidateStressPicture(panels->m_StressGPU);
		render::InvalidateEditorPreviewPicture(panels->m_Preview);
		drawFrame();
		drawFrame();

		for (SDL_Texture* const* texture : textures)
		{
			CHECK(*texture != nullptr);
			u8 alpha = OLD_TEXTURE_ALPHA;
			SDL_GetTextureAlphaMod(*texture, &alpha);
			CHECK(alpha != OLD_TEXTURE_ALPHA);
		}

		DestroyPanels(*panels, editorGpu);
	}

	// Shows the stress picture in an area of `area` for some frames and checks the picture, its pixels and its texture have
	// that size.
	void CheckStressPictureSize
	(
		Panels& panels,
		editor::EditorGPU& editorGpu,
		const SharedInputs& inputs,
		editor::StressPictureSize area,
		const char* what
	)
	{
		panels.m_StressRequest = area;
		bool isRecordedTextureAlive = true;

		for (int frame = 0; frame < STRESS_RESIZE_FRAME_COUNT; ++frame)
		{
			// the editor's order: ImGui records the last frame's texture, the panel updates, then the draw data renders
			SDL_Texture* const recorded = panels.m_StressGPU.m_Texture;
			UpdatePanels(panels, editorGpu, inputs, STRESS_BIT);

			if (recorded != nullptr)
			{
				isRecordedTextureAlive =
					isRecordedTextureAlive &&
					SDL_RenderTexture(inputs.m_Renderer, recorded, nullptr, nullptr);
			}
		}

		Check(isRecordedTextureAlive, "the texture ImGui recorded before a resize still renders after it");

		const editor::StressGPU& gpu = panels.m_StressGPU;
		f32 textureWidth = 0.0f;
		f32 textureHeight = 0.0f;

		if (gpu.m_Texture != nullptr)
		{
			SDL_GetTextureSize(gpu.m_Texture, &textureWidth, &textureHeight);
		}

		std::printf("  stress picture %u x %u\n", gpu.m_Width, gpu.m_Height);
		Check
		(
			gpu.m_Width == area.m_Width &&
			gpu.m_Height == area.m_Height &&
			gpu.m_Pixels.size() == static_cast<size_t>(area.m_Width) * area.m_Height * 4 &&
			static_cast<u32>(textureWidth) == area.m_Width &&
			static_cast<u32>(textureHeight) == area.m_Height,
			what
		);
	}

	// The stress picture is rendered at the size it is shown at, not stretched from a fixed one.
	void RunStressResize(const SharedInputs& inputs)
	{
		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<Panels> panels = std::make_unique<Panels>();
		PreparePanels(*panels);

		for (int frame = 0; frame < MAXIMUM_FRAME_COUNT && !AreDrawn(*panels, STRESS_BIT); ++frame)
		{
			UpdatePanels(*panels, editorGpu, inputs, STRESS_BIT);
		}

		Check
		(
			panels->m_StressGPU.m_Width == editor::STRESS_PICTURE_WIDTH &&
			panels->m_StressGPU.m_Height == editor::STRESS_PICTURE_HEIGHT,
			"the stress picture starts at its default size"
		);

		// as if the GPU had no memory for this size a long time ago: it is tried again
		panels->m_StressGPU.m_RefusedSize =
		{
			.m_Width = STRESS_AREA_720P.m_Width,
			.m_Height = STRESS_AREA_720P.m_Height,
			.m_Age = render::REFUSED_RENDER_SIZE_RETRY_UPDATES,
		};

		CheckStressPictureSize(*panels, editorGpu, inputs, STRESS_AREA_720P, "a 1280 x 720 area is rendered 1:1");

		CheckStressPictureSize(*panels, editorGpu, inputs, STRESS_AREA_4K, "a 3840 x 2160 area is rendered 1:1");

		DestroyPanels(*panels, editorGpu);
	}

	// Native Vulkan (no SDL_Renderer, the renderer's colour target is sampled by the UI itself): resizing and recreating the
	// stress renderer under the validation layer reports nothing, keeps drawing, and never leaves the panel pointing at a
	// destroyed colour target.
	void RunNativeVulkanRecreate(const SharedInputs& inputs)
	{
		std::printf("native Vulkan stress resize and recreate\n");
		SDL_Window* const window = SDL_CreateWindow("stress-native-vulkan", 64, 64, SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN);

		if (window == nullptr)
		{
			std::printf("SKIP: no Vulkan window: %s\n", SDL_GetError());
			engine::test::MarkTestSkipped();

			return;
		}

		const ScopedEnvironmentVariable validation("PRISMLAB_VULKAN_VALIDATION", "1");
		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		editor::AttachEditorGPUWindow(editorGpu, window);
		const std::unique_ptr<Panels> panels = std::make_unique<Panels>();
		PreparePanels(*panels);
		SharedInputs nativeInputs = inputs;
		nativeInputs.m_Renderer = nullptr;

		for (int frame = 0; frame < MAXIMUM_FRAME_COUNT && !AreDrawn(*panels, STRESS_BIT); ++frame)
		{
			UpdatePanels(*panels, editorGpu, nativeInputs, STRESS_BIT);
		}

		if (!AreDrawn(*panels, STRESS_BIT))
		{
			std::printf("SKIP: no native Vulkan device\n");
			engine::test::MarkTestSkipped();
			DestroyPanels(*panels, editorGpu);
			SDL_DestroyWindow(window);

			return;
		}

		editor::StressGPU& gpu = panels->m_StressGPU;
		const u32 messagesBefore = render::GetValidationMessageCount(editorGpu.m_Device);
		std::printf("  validation layer %s\n", render::IsValidationActive(editorGpu.m_Device) ? "active" : "NOT active");
		render::TextureHandle recordedTarget = gpu.m_Renderer.m_ColorTarget; // what the UI's descriptor was made from
		bool isRecordedTargetAlive = true;

		// the host's order: the UI samples last frame's target, the panel updates (resize or recreate), the UI records the new one
		const auto step = [&](const char* what)
		{
			for (int frame = 0; frame < STRESS_RESIZE_FRAME_COUNT; ++frame)
			{
				UpdatePanels(*panels, editorGpu, nativeInputs, STRESS_BIT);
				isRecordedTargetAlive = isRecordedTargetAlive &&
					(core::IsNullHandle(recordedTarget) ||
						render::GetVulkanTextureView(editorGpu.m_Device, recordedTarget) != VK_NULL_HANDLE);

				// the host publishes the target to the UI only while the panel has a picture
				recordedTarget = gpu.m_HasPicture ? gpu.m_Renderer.m_ColorTarget : render::TextureHandle{};
			}

			std::printf("  %s: %u x %u, renderer serial %u\n", what, gpu.m_Width, gpu.m_Height, gpu.m_RendererSerial);
		};

		const u32 serialBefore = gpu.m_RendererSerial;
		panels->m_StressRequest = STRESS_AREA_720P;
		step("resize to 720p");
		Check(gpu.m_Width == STRESS_AREA_720P.m_Width && gpu.m_HasPicture, "the target follows the area and draws again");
		panels->m_Stress.m_InstanceCountIndex = 1;
		editor::RebuildStressScene(panels->m_Stress);
		step("recreate for 10000 instances");
		Check(gpu.m_RendererSerial == serialBefore + 1 && gpu.m_HasPicture, "a new scene recreates the renderer and draws");
		panels->m_StressRequest = STRESS_AREA_4K;
		panels->m_Stress.m_InstanceCountIndex = 0;
		editor::RebuildStressScene(panels->m_Stress);
		step("resize and recreate together");
		Check
		(
			gpu.m_Width == STRESS_AREA_4K.m_Width && gpu.m_HasPicture,
			"resize and recreate in one frame draw at the new size"
		);

		Check(isRecordedTargetAlive, "the target the UI sampled last frame was never destroyed under it");

		if (render::IsValidationActive(editorGpu.m_Device))
		{
			Check
			(
				render::GetValidationMessageCount(editorGpu.m_Device) == messagesBefore,
				"the validation layer reported nothing"
			);
		}

		DestroyPanels(*panels, editorGpu);
		SDL_DestroyWindow(window);
	}

	// Draws the panels of `panelBits` on one EditorGPU until each has its picture, copies the pictures and shuts down.
	void DrawPanels(const SharedInputs& inputs, u32 panelBits, PanelPictures& pictures)
	{
		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<Panels> panels = std::make_unique<Panels>();
		PreparePanels(*panels);
		g_LoggedDeviceCount = 0;

		const auto frame = [&]()
		{
			UpdatePanels(*panels, editorGpu, inputs, panelBits);
			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
		};

		RunFramesUntil
		(
			frame,
			[&]() { return AreDrawn(*panels, panelBits); }
		);

		Check(AreDrawn(*panels, panelBits), "every panel drew its picture");
		Check(g_LoggedDeviceCount == 1u, "the renderer created one device");
		Check(editorGpu.m_DeviceCreateCount == 1, "EditorGPU counts one device creation");

		if ((panelBits & MODEL_VIEWER_BIT) != 0)
		{
			pictures.m_ModelViewer = panels->m_ModelViewerGpu.m_Pixels;
		}

		if ((panelBits & STRESS_BIT) != 0)
		{
			pictures.m_Stress = panels->m_StressGPU.m_Pixels;
		}

		if ((panelBits & PREVIEW_BIT) != 0)
		{
			pictures.m_Preview = panels->m_Preview.m_Pixels;
			Check
			(
				panels->m_PreviewState == render::MaterialProgramState::READY &&
				(panels->m_PreviewError == nullptr || panels->m_PreviewError->empty()),
				"the preview reports its shader as ready"
			);
		}

		DestroyPanels(*panels, editorGpu);
	}

	// A picture was drawn (not empty, not one flat colour) and both runs drew the same bytes.
	void CheckSamePicture(const std::vector<u8>& shared, const std::vector<u8>& alone, const char* what)
	{
		bool isFlat = true;

		for (size_t byte = 4; byte < shared.size() && isFlat; ++byte)
		{
			isFlat = shared[byte] == shared[byte % 4];
		}

		std::printf("%s: %zu and %zu bytes\n", what, shared.size(), alone.size());
		Check(!shared.empty() && !isFlat, "the picture is not empty and not one colour");
		Check(shared == alone, "the shared device draws the same bytes as a device of the panel's own");
	}

	// RGBA8 rows, top row first, as the panels read their pictures back.
	void SavePicture(const char* folder, const char* name, std::vector<u8>& rgba, u32 width, u32 height)
	{
		const std::string path = std::string(folder) + "/" + name;
		SDL_Surface* surface = nullptr;

		if (rgba.size() == static_cast<size_t>(width) * height * 4)
		{
			const int pitch = static_cast<int>(width * 4);
			surface = SDL_CreateSurfaceFrom
			(
				static_cast<int>(width),
				static_cast<int>(height),
				SDL_PIXELFORMAT_RGBA32,
				rgba.data(),
				pitch
			);
		}

		Check(surface != nullptr && SDL_SaveBMP(surface, path.c_str()), "the picture is saved");
		SDL_DestroySurface(surface);
	}

	void RunFailedDevice(const SharedInputs& inputs)
	{
		std::printf("after a failed device creation\n");
		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		// The real render::CreateDevice runs and fails: it does not know this backend name, on any machine.
		editorGpu.m_BackendRequest = UNKNOWN_BACKEND_NAME;
		const std::unique_ptr<Panels> panels = std::make_unique<Panels>();
		PreparePanels(*panels);
		g_LoggedDeviceCount = 0;

		for (int frame = 0; frame < FAILED_DEVICE_FRAME_COUNT; ++frame)
		{
			UpdatePanels(*panels, editorGpu, inputs, ALL_PANEL_BITS);
		}

		Check(g_LoggedDeviceCount == 0u && !editorGpu.m_IsReady, "the renderer created no device");
		// three panels asked on each of three frames: one attempt, never a second
		Check(editorGpu.m_HasTriedCreate && editorGpu.m_DeviceCreateCount == 1, "the creation was tried once and not again");

		Check
		(
			panels->m_ModelViewerGpu.m_Texture == nullptr &&
			panels->m_StressGPU.m_Texture == nullptr &&
			panels->m_Preview.m_Texture == nullptr,
			"no panel has a texture"
		);

		Check
		(
			panels->m_ModelViewerGpu.m_HasTriedCreate &&
			panels->m_StressGPU.m_HasTriedCreate &&
			panels->m_Preview.m_HasTriedCreate,
			"every panel remembers that it tried"
		);

		Check
		(
			!panels->m_ModelViewerGpu.m_IsReady && !panels->m_StressGPU.m_IsReady && !panels->m_Preview.m_IsReady,
			"no panel is ready"
		);

		Check(editorGpu.m_ShaderService == nullptr, "no shader service without a device");
		DestroyPanels(*panels, editorGpu);
	}

	// Updates the panels of `panelBits` for `frameCount` frames.
	void UpdatePanelFrames
	(
		Panels& panels,
		editor::EditorGPU& editorGpu,
		const SharedInputs& inputs,
		u32 panelBits,
		int frameCount
	)
	{
		for (int frame = 0; frame < frameCount; ++frame)
		{
			UpdatePanels(panels, editorGpu, inputs, panelBits);
		}
	}

	// The particles and the culling choice of Renderer Stress, and the bloom of the Model Viewer.
	void RunParticlesAndBloom(const SharedInputs& inputs)
	{
		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<Panels> panels = std::make_unique<Panels>();
		PreparePanels(*panels);

		for (int frame = 0; frame < MAXIMUM_FRAME_COUNT && !AreDrawn(*panels, STRESS_BIT); ++frame)
		{
			UpdatePanels(*panels, editorGpu, inputs, STRESS_BIT);
		}

		const std::vector<u8> withoutParticles = panels->m_StressGPU.m_Pixels;
		panels->m_Stress.m_AreParticlesShown = true;
		UpdatePanelFrames(*panels, editorGpu, inputs, STRESS_BIT, PARTICLE_FRAME_COUNT);
		const std::vector<u8> withParticles = panels->m_StressGPU.m_Pixels;
		panels->m_Stress.m_AreParticlesShown = false;
		UpdatePanelFrames(*panels, editorGpu, inputs, STRESS_BIT, STRESS_RESIZE_FRAME_COUNT);

		Check(!withoutParticles.empty(), "the stress picture was drawn");
		Check(withParticles != withoutParticles, "the particles change the stress picture");
		Check(panels->m_StressGPU.m_Pixels == withoutParticles, "without the particles the first picture is back");

		panels->m_Stress.m_CullChoice = editor::StressCullChoice::CPU;
		UpdatePanelFrames(*panels, editorGpu, inputs, STRESS_BIT, STRESS_RESIZE_FRAME_COUNT);
		Check(!panels->m_StressGPU.m_Renderer.m_DidLastFrameUseGpuCulling, "CPU culling is used when it is chosen");
		panels->m_Stress.m_CullChoice = editor::StressCullChoice::GPU;
		UpdatePanelFrames(*panels, editorGpu, inputs, STRESS_BIT, STRESS_RESIZE_FRAME_COUNT);
		Check
		(
			panels->m_StressGPU.m_Renderer.m_DidLastFrameUseGpuCulling ||
			!editorGpu.m_Device.m_Capabilities.m_SupportsIndirectDraw ||
			editorGpu.m_Device.m_Capabilities.m_DeviceType == render::DeviceType::CPU,
			"GPU culling is used when it is chosen"
		);

		panels->m_Stress.m_CullChoice = editor::StressCullChoice::AUTO;

		editor::ModelViewerRequest& request = panels->m_ModelViewer.m_Request;
		request.m_Bloom.m_IsEnabled = false;

		const auto frame = [&]() { UpdatePanels(*panels, editorGpu, inputs, MODEL_VIEWER_BIT); };

		RunFramesUntil
		(
			frame,
			[&]() { return AreDrawn(*panels, MODEL_VIEWER_BIT); }
		);

		const std::vector<u8> withoutBloom = panels->m_ModelViewerGpu.m_Pixels;
		request.m_Bloom.m_IsEnabled = true;
		request.m_Bloom.m_Intensity = STRONG_BLOOM_INTENSITY;
		UpdatePanelFrames(*panels, editorGpu, inputs, MODEL_VIEWER_BIT, STRESS_RESIZE_FRAME_COUNT);

		Check(!withoutBloom.empty(), "the model picture was drawn");
		Check(panels->m_ModelViewerGpu.m_Pixels != withoutBloom, "the bloom changes the model picture");

		DestroyPanels(*panels, editorGpu);
	}

	// What a user of an empty project picks: the bundled helmet, lit by the procedural sky and then by the bundled courtyard
	// (OpenEXR).
	void RunBundledShowcase(const SharedInputs& inputs)
	{
		std::string studioPath;
		REQUIRE_MESSAGE(render::FindStudioEnvironment(studioPath, SDL_GetBasePath()), "the Assets folder above the test");
		const std::string folder = studioPath.substr(0, studioPath.find_last_of('/'));

		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<Panels> panels = std::make_unique<Panels>();
		editor::ModelViewerPanel& panel = panels->m_ModelViewer;
		editor::ModelViewerRequest& request = panel.m_Request;
		request.m_IsOrbiting = false;
		i32 index = -1;
		REQUIRE(editor::SelectAssetFile
		(
			folder.c_str(),
			"FlightHelmet_1k.glb",
			0,
			index,
			request.m_ModelPath,
			editor::ASSET_PATH_CAPACITY
		));

		UpdatePanels(*panels, editorGpu, inputs, MODEL_VIEWER_BIT);
		const std::vector<u8> underSky = panels->m_ModelViewerGpu.m_Pixels;
		CHECK_MESSAGE(panel.m_Status.empty(), panel.m_Status);

		REQUIRE(editor::SelectAssetFile
		(
			folder.c_str(),
			"Courtyard.exr",
			0,
			index,
			request.m_EnvironmentPath,
			editor::ASSET_PATH_CAPACITY
		));

		UpdatePanels(*panels, editorGpu, inputs, MODEL_VIEWER_BIT);
		CHECK_MESSAGE(panel.m_Status.empty(), panel.m_Status);
		const std::vector<u8>& underCourtyard = panels->m_ModelViewerGpu.m_Pixels;
		Check(!underSky.empty() && !underCourtyard.empty(), "both pictures were drawn");
		Check(underSky != underCourtyard, "the courtyard lights the model differently from the sky");

		DestroyPanels(*panels, editorGpu);
	}

	// What one in-frame load of FlightHelmet did: the parallel loops of the frame that loaded it and of a steady frame before it.
	struct InFrameLoadResult
	{
		bool m_IsMeasured = false; // false: the device samples no compressed colour format, so no texture is encoded
		u64 m_SteadyLoopCount = 0;
		u64 m_LoadLoopCount = 0;
		u64 m_LoadItemCount = 0;
		render::CompressionQuality m_Quality = render::CompressionQuality::BALANCED;
	};

	// Loads the bundled FlightHelmet in one frame with no background load (a tour, a demo, a capture) on a fresh device;
	// `cacheFolder` (may be empty) is the folder the viewer keeps compressed textures in.
	InFrameLoadResult LoadHelmetInFrame(const SharedInputs& inputs, const std::string& cacheFolder)
	{
		InFrameLoadResult result;
		std::string studioPath;
		REQUIRE_MESSAGE(render::FindStudioEnvironment(studioPath, SDL_GetBasePath()), "the Assets folder above the test");
		const std::string folder = studioPath.substr(0, studioPath.find_last_of('/'));

		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<Panels> panels = std::make_unique<Panels>();
		panels->m_ModelViewerGpu.m_TextureCacheDirectory = cacheFolder;
		PreparePanels(*panels);

		const auto frame = [&]()
		{
			UpdatePanels(*panels, editorGpu, inputs, MODEL_VIEWER_BIT);
			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
		};

		RunFramesUntil
		(
			frame,
			[&]() { return AreDrawn(*panels, MODEL_VIEWER_BIT); }
		);

		REQUIRE_MESSAGE(AreDrawn(*panels, MODEL_VIEWER_BIT), "the grid was drawn before the model is picked");
		const render::TextureCodecSupport support = render::QueryTextureCodecSupport(editorGpu.m_Device.m_Capabilities);

		if (!support.m_HasBC7 && !support.m_HasASTC4x4)
		{
			std::printf("SKIP: the device samples no compressed colour format, so the model's textures are not encoded\n");
			DestroyPanels(*panels, editorGpu);

			return result;
		}

		const jobs::JobStats beforeSteadyFrame = jobs::GetJobStats(*inputs.m_Jobs);
		UpdatePanels(*panels, editorGpu, inputs, MODEL_VIEWER_BIT);
		const jobs::JobStats afterSteadyFrame = jobs::GetJobStats(*inputs.m_Jobs);
		result.m_SteadyLoopCount = afterSteadyFrame.m_ParallelForCallCount - beforeSteadyFrame.m_ParallelForCallCount;

		editor::ModelViewerRequest& request = panels->m_ModelViewer.m_Request;
		i32 index = -1;
		REQUIRE(editor::SelectAssetFile
		(
			folder.c_str(),
			"FlightHelmet_1k.glb",
			0,
			index,
			request.m_ModelPath,
			editor::ASSET_PATH_CAPACITY
		));

		const jobs::JobStats beforeLoad = jobs::GetJobStats(*inputs.m_Jobs);
		UpdatePanels(*panels, editorGpu, inputs, MODEL_VIEWER_BIT);
		const jobs::JobStats afterLoad = jobs::GetJobStats(*inputs.m_Jobs);
		result.m_LoadLoopCount = afterLoad.m_ParallelForCallCount - beforeLoad.m_ParallelForCallCount;
		result.m_LoadItemCount = afterLoad.m_ParallelForItemCount - beforeLoad.m_ParallelForItemCount;
		result.m_Quality = panels->m_ModelViewerGpu.m_Viewer.m_TextureQuality;
		result.m_IsMeasured = true;

		CHECK_MESSAGE(panels->m_ModelViewer.m_Status.empty(), panels->m_ModelViewer.m_Status);
		Check(panels->m_ModelViewerGpu.m_LoadedModelPath == request.m_ModelPath, "the model loaded inside that frame");
		DestroyPanels(*panels, editorGpu);

		return result;
	}

	// A model that loads inside the frame (a tour, a demo, a capture: no background load) encodes its textures on the editor's
	// workers: the frame that loads FlightHelmet runs more parallel loops than a frame that draws it.
	void RunInFrameModelLoadUsesTheWorkers(const SharedInputs& inputs)
	{
		const InFrameLoadResult result = LoadHelmetInFrame(inputs, "");

		if (!result.m_IsMeasured)
		{
			return;
		}

		// FlightHelmet has several textures of 1024 x 1024: each level of each one is a parallel loop of its block rows.
		CHECK_MESSAGE
		(
			result.m_LoadLoopCount > result.m_SteadyLoopCount,
			"loops in the load frame " << result.m_LoadLoopCount << ", in a steady frame " << result.m_SteadyLoopCount
		);

		CHECK_MESSAGE(result.m_LoadItemCount > 0, "the loops had block rows to share");
	}

	// A model chosen over unsaved Outliner edits, then "Discard and load": the loaded scene stays and the choice goes back
	// to the model on screen. With `isStillLoading` Load is pressed before the chosen model arrived.
	void RunSceneLoadOverAChosenModel(const SharedInputs& inputs, bool isStillLoading)
	{
		std::string studioPath;
		REQUIRE_MESSAGE(render::FindStudioEnvironment(studioPath, SDL_GetBasePath()), "the Assets folder above the test");
		const std::string folder = studioPath.substr(0, studioPath.find_last_of('/'));
		const ScopedTemporaryPath sceneFile("load_over_model_test_scene.json"); // before the shutdown: removed after it
		const std::string scenePath = sceneFile.m_Path.string();

		reflect::Registry registry = reflect::MakeRegistry();
		editor::RegisterEditorReflection(registry);
		material::RegisterNodeRecords(registry);
		std::string errors;
		REQUIRE(reflect::FinalizeRegistry(registry, &errors));

		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const std::unique_ptr<editor::OutlinerPanel> outliner = std::make_unique<editor::OutlinerPanel>();
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		editor::BindOutliner(*outliner, { .m_Registry = &registry });
		std::snprintf(outliner->m_ScenePath, sizeof outliner->m_ScenePath, "%s", scenePath.c_str());
		editor::ModelViewerRequest& request = panel->m_Request;
		request.m_IsOrbiting = false;
		std::snprintf(panel->m_ModelFolder, sizeof panel->m_ModelFolder, "%s", folder.c_str());
		panel->m_ModelFileNames = { "FlightHelmet_1k.glb", "ToyCar.glb" };

		const auto choose = [&](i32 entry)
		{
			REQUIRE(editor::SelectAssetFile
			(
				panel->m_ModelFolder,
				panel->m_ModelFileNames[static_cast<size_t>(entry)].c_str(),
				entry,
				panel->m_ModelIndex,
				request.m_ModelPath,
				editor::ASSET_PATH_CAPACITY
			));
		};

		const auto frame = [&]()
		{
			editor::UpdateModelViewerGPU
			(
				*gpu,
				editorGpu,
				inputs.m_Renderer,
				*panel,
				inputs.m_Material,
				outliner.get(),
				inputs.m_Jobs
			);

			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
		};

		choose(0);
		const std::string shownPath = request.m_ModelPath;

		RunFramesUntil
		(
			frame,
			[&]() { return outliner->m_ModelKey == shownPath; }
		);

		REQUIRE(outliner->m_ModelKey == shownPath);

		editor::OutlinerAddNode(*outliner, {}, "saved");
		REQUIRE(editor::OutlinerSave(*outliner));
		const u32 savedNodeCount = scene::NodeCount(outliner->m_Scene);
		editor::OutlinerAddNode(*outliner, {}, "unsaved");
		choose(1);
		const std::string chosenPath = request.m_ModelPath;
		frame();

		RunFramesUntil
		(
			frame,
			[&]() { return isStillLoading || outliner->m_IsModelChangeWaiting; }
		);

		REQUIRE(outliner->m_IsModelChangeWaiting != isStillLoading);
		REQUIRE(editor::OutlinerLoad(*outliner));

		// until the chosen model's load is over
		frame();
		RunFramesUntil
		(
			frame,
			[&]() { return gpu->m_ModelLoad->m_Stage == editor::ModelLoadStage::IDLE; }
		);

		CHECK(outliner->m_ModelKey == shownPath);
		CHECK(scene::NodeCount(outliner->m_Scene) == savedNodeCount);
		CHECK(std::string(request.m_ModelPath) == shownPath);
		CHECK(panel->m_ModelIndex == 0);

		// choosing it again is a new choice, and nothing is unsaved: it loads
		choose(1);

		RunFramesUntil
		(
			frame,
			[&]() { return outliner->m_ModelKey == chosenPath; }
		);

		CHECK(outliner->m_ModelKey == chosenPath);

		// The frame that takes the model draws its parts where they belong, not at the origin.
		const std::vector<core::Affine> drawnWorlds = gpu->m_SceneWorlds;
		editor::UpdateOutliner(*outliner);
		std::vector<core::Affine> sceneWorlds;
		std::vector<u8> shown;
		scene::ExportInstanceWorlds(outliner->m_Scene, outliner->m_ModelInstanceCount, sceneWorlds, shown);
		REQUIRE(!sceneWorlds.empty());
		REQUIRE(drawnWorlds.size() == sceneWorlds.size());
		CHECK(std::memcmp(drawnWorlds.data(), sceneWorlds.data(), sceneWorlds.size() * sizeof(core::Affine)) == 0);
	}

	// The .ktx2 files of the texture cache folder.
	size_t CountCacheFiles(const std::filesystem::path& folder)
	{
		size_t count = 0;
		std::error_code error;

		for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder, error))
		{
			count += entry.path().extension() == ".ktx2" ? 1 : 0;
		}

		return count;
	}

	// The in-frame load takes the fastest preset and keeps its compressed textures in the cache folder: the first load writes
	// the files, a second load on a fresh device reads them (its frame runs fewer encode loops) and writes no more.
	void RunInFrameModelLoadUsesTheTextureCache(const SharedInputs& inputs)
	{
		const ScopedTemporaryPath cacheFolder("in_frame_texture_cache_test");
		const std::filesystem::path& folder = cacheFolder.m_Path;
		std::error_code error;
		std::filesystem::remove_all(folder, error);
		std::filesystem::create_directories(folder, error);

		const InFrameLoadResult first = LoadHelmetInFrame(inputs, folder.string());

		if (first.m_IsMeasured)
		{
			const size_t writtenCount = CountCacheFiles(folder);
			const InFrameLoadResult second = LoadHelmetInFrame(inputs, folder.string());
			Check(first.m_Quality == render::CompressionQuality::FAST, "the in-frame load takes the fastest preset");
			CHECK_MESSAGE(writtenCount > 0, "the first load wrote compressed textures to the cache folder");
			CHECK_MESSAGE
			(
				CountCacheFiles(folder) == writtenCount,
				"the second load wrote nothing new: every texture was a hit"
			);

			CHECK_MESSAGE
			(
				second.m_LoadLoopCount < first.m_LoadLoopCount,
				"encode loops in the first load " << first.m_LoadLoopCount << ", in the cached load " << second.m_LoadLoopCount
			);
		}
	}

	// The built-in model chosen over unsaved Outliner edits, then the shown file again: the question goes, and no permission
	// given to it stays behind for a later choice.
	void RunShownModelChosenAgain(const SharedInputs& inputs)
	{
		std::string studioPath;
		REQUIRE_MESSAGE(render::FindStudioEnvironment(studioPath, SDL_GetBasePath()), "the Assets folder above the test");
		const std::string shownPath = studioPath.substr(0, studioPath.find_last_of('/')) + "/ToyCar.glb";

		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const std::unique_ptr<editor::OutlinerPanel> outliner = std::make_unique<editor::OutlinerPanel>();
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		editor::ModelViewerRequest& request = panel->m_Request;
		request.m_IsOrbiting = false;

		const auto frame = [&]()
		{
			editor::UpdateModelViewerGPU
			(
				*gpu,
				editorGpu,
				inputs.m_Renderer,
				*panel,
				inputs.m_Material,
				outliner.get(),
				inputs.m_Jobs
			);

			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
		};

		std::snprintf(request.m_ModelPath, sizeof request.m_ModelPath, "%s", shownPath.c_str());

		RunFramesUntil
		(
			frame,
			[&]() { return outliner->m_ModelKey == shownPath; }
		);

		REQUIRE(outliner->m_ModelKey == shownPath);

		outliner->m_HasUnsavedEdits = true;
		request.m_ModelPath[0] = '\0';
		frame();
		REQUIRE(outliner->m_IsModelChangeWaiting);
		REQUIRE(!panel->m_Status.empty());

		std::snprintf(request.m_ModelPath, sizeof request.m_ModelPath, "%s", shownPath.c_str());
		outliner->m_IsModelChangeAllowed = true; // the button was clicked in the same frame
		frame();
		CHECK(!outliner->m_IsModelChangeWaiting);
		CHECK(!outliner->m_IsModelChangeAllowed);
		CHECK_MESSAGE(panel->m_Status.empty(), panel->m_Status);

		request.m_ModelPath[0] = '\0';
		frame();
		CHECK(outliner->m_IsModelChangeWaiting);
		CHECK(outliner->m_ModelKey == shownPath);
	}

	// A model held over unsaved Outliner edits, another choice, then the first again: discarding the edits still shows it.
	void RunHeldModelChosenAgain(const SharedInputs& inputs)
	{
		std::string studioPath;
		REQUIRE_MESSAGE(render::FindStudioEnvironment(studioPath, SDL_GetBasePath()), "the Assets folder above the test");
		const std::string folder = studioPath.substr(0, studioPath.find_last_of('/'));

		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const std::unique_ptr<editor::OutlinerPanel> outliner = std::make_unique<editor::OutlinerPanel>();
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		editor::ModelViewerRequest& request = panel->m_Request;
		request.m_IsOrbiting = false;
		char shownPath[editor::ASSET_PATH_CAPACITY] = {};
		char heldPath[editor::ASSET_PATH_CAPACITY] = {};
		i32 index = -1;
		REQUIRE(editor::SelectAssetFile(folder.c_str(), "FlightHelmet_1k.glb", 0, index, shownPath, editor::ASSET_PATH_CAPACITY)
		);

		REQUIRE(editor::SelectAssetFile(folder.c_str(), "ToyCar.glb", 0, index, heldPath, editor::ASSET_PATH_CAPACITY));

		const auto frame = [&]()
		{
			editor::UpdateModelViewerGPU
			(
				*gpu,
				editorGpu,
				inputs.m_Renderer,
				*panel,
				inputs.m_Material,
				outliner.get(),
				inputs.m_Jobs
			);

			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
		};

		std::snprintf(request.m_ModelPath, sizeof request.m_ModelPath, "%s", shownPath);

		RunFramesUntil
		(
			frame,
			[&]() { return outliner->m_ModelKey == shownPath; }
		);

		REQUIRE(outliner->m_ModelKey == shownPath);

		outliner->m_HasUnsavedEdits = true;
		std::snprintf(request.m_ModelPath, sizeof request.m_ModelPath, "%s", heldPath);

		RunFramesUntil
		(
			frame,
			[&]() { return outliner->m_IsModelChangeWaiting; }
		);

		REQUIRE(outliner->m_IsModelChangeWaiting);

		request.m_ModelPath[0] = '\0'; // the built-in sphere, held over the edits as well
		frame();
		std::snprintf(request.m_ModelPath, sizeof request.m_ModelPath, "%s", heldPath);
		frame();
		outliner->m_IsModelChangeAllowed = true; // "Discard edits and show the model"

		RunFramesUntil
		(
			frame,
			[&]() { return outliner->m_ModelKey == heldPath; }
		);

		CHECK(outliner->m_ModelKey == heldPath);
	}

	// The panel's GPU culling choice on a software rasteriser builds no culling pipelines: building them can hang there.
	void RunStressCullOnSoftwareRasterizer(const SharedInputs& inputs)
	{
		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		REQUIRE(editor::EnsureEditorGPU(editorGpu));
		// whatever this machine has, the device is told to be a software rasteriser before a renderer is made on it
		editorGpu.m_Device.m_Capabilities.m_DeviceType = render::DeviceType::CPU;
		const std::unique_ptr<Panels> panels = std::make_unique<Panels>();
		PreparePanels(*panels);

		for (int frame = 0; frame < MAXIMUM_FRAME_COUNT && !AreDrawn(*panels, STRESS_BIT); ++frame)
		{
			UpdatePanels(*panels, editorGpu, inputs, STRESS_BIT);
		}

		REQUIRE(AreDrawn(*panels, STRESS_BIT));
		panels->m_Stress.m_CullChoice = editor::StressCullChoice::GPU;
		UpdatePanelFrames(*panels, editorGpu, inputs, STRESS_BIT, STRESS_RESIZE_FRAME_COUNT);

		CHECK(!panels->m_StressGPU.m_Renderer.m_IsGpuCullingReady);
		CHECK(!panels->m_StressGPU.m_Renderer.m_DidLastFrameUseGpuCulling);

		DestroyPanels(*panels, editorGpu);
	}

	// An import that ends, without a model, when the test says so. `userData` is the test's std::atomic<bool>.
	bool ImportThatFailsWhenTold(const char*, render::ModelAsset&, render::GLTFReport& report, void* userData)
	{
		const std::atomic<bool>& mayEnd = *static_cast<const std::atomic<bool>*>(userData);
		const u64 deadline = SDL_GetTicks() + BACKGROUND_WORK_TIMEOUT_MILLISECONDS;

		while (!mayEnd.load(std::memory_order_acquire) && SDL_GetTicks() < deadline)
		{
			SDL_Delay(1);
		}

		report.m_Error = "no such model";

		return false;
	}

	// A model held over unsaved Outliner edits, then one that fails to load: nothing waits for an answer any more.
	void RunFailedModelAfterAHeldOne(const SharedInputs& inputs)
	{
		std::string studioPath;
		REQUIRE_MESSAGE(render::FindStudioEnvironment(studioPath, SDL_GetBasePath()), "the Assets folder above the test");
		const std::string folder = studioPath.substr(0, studioPath.find_last_of('/'));

		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const std::unique_ptr<editor::OutlinerPanel> outliner = std::make_unique<editor::OutlinerPanel>();
		std::atomic<bool> mayImportEnd{ false }; // outlives the load that reads it
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		editor::ModelViewerRequest& request = panel->m_Request;
		request.m_IsOrbiting = false;
		char shownPath[editor::ASSET_PATH_CAPACITY] = {};
		char heldPath[editor::ASSET_PATH_CAPACITY] = {};
		i32 index = -1;
		REQUIRE(editor::SelectAssetFile(folder.c_str(), "FlightHelmet_1k.glb", 0, index, shownPath, editor::ASSET_PATH_CAPACITY)
		);

		REQUIRE(editor::SelectAssetFile(folder.c_str(), "ToyCar.glb", 0, index, heldPath, editor::ASSET_PATH_CAPACITY));

		const auto frame = [&]()
		{
			editor::UpdateModelViewerGPU
			(
				*gpu,
				editorGpu,
				inputs.m_Renderer,
				*panel,
				inputs.m_Material,
				outliner.get(),
				inputs.m_Jobs
			);

			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
		};

		std::snprintf(request.m_ModelPath, sizeof request.m_ModelPath, "%s", shownPath);

		RunFramesUntil
		(
			frame,
			[&]() { return outliner->m_ModelKey == shownPath; }
		);

		REQUIRE(outliner->m_ModelKey == shownPath);

		outliner->m_HasUnsavedEdits = true;
		std::snprintf(request.m_ModelPath, sizeof request.m_ModelPath, "%s", heldPath);

		RunFramesUntil
		(
			frame,
			[&]() { return outliner->m_IsModelChangeWaiting; }
		);

		REQUIRE(outliner->m_IsModelChangeWaiting);

		gpu->m_ModelLoad->m_Import = ImportThatFailsWhenTold;
		gpu->m_ModelLoad->m_ImportUserData = &mayImportEnd;

		// "Discard edits and show the model" pressed while the model that will fail is chosen
		outliner->m_IsModelChangeAllowed = true;
		std::snprintf(request.m_ModelPath, sizeof request.m_ModelPath, "%s/missing.glb", folder.c_str());

		// The question was about the other model: it ends with the choice, not with the end of this one's load.
		frame();
		CHECK(!outliner->m_IsModelChangeWaiting);
		CHECK(panel->m_Status == "Loading model...");
		mayImportEnd.store(true, std::memory_order_release);

		RunFramesUntil
		(
			frame,
			[&]() { return gpu->m_HasModelLoadFailed; }
		);

		CHECK(gpu->m_HasModelLoadFailed);
		CHECK(!outliner->m_IsModelChangeWaiting);
		CHECK(!outliner->m_IsModelChangeAllowed);
		CHECK(outliner->m_HasUnsavedEdits);
	}

	// A material that does not compile, then one that does: the viewer stops showing the error of the first.
	void RunMaterialErrorIsCleared(const SharedInputs& inputs)
	{
		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		panel->m_Request.m_IsOrbiting = false;
		panel->m_Request.m_UsesGraphMaterial = true;

		const auto updateUntil = [&](const editor::MaterialResult& material, render::MaterialProgramState state)
		{
			const u64 deadline = SDL_GetTicks() + BACKGROUND_WORK_TIMEOUT_MILLISECONDS;

			while (SDL_GetTicks() < deadline)
			{
				editor::UpdateModelViewerGPU(*gpu, editorGpu, inputs.m_Renderer, *panel, &material, nullptr, inputs.m_Jobs);

				if (gpu->m_GraphVersion == material.m_Version && gpu->m_Viewer.m_GraphCompile.m_State == state)
				{
					return true;
				}

				SDL_Delay(FRAME_PAUSE_MILLISECONDS);
			}

			return false;
		};

		editor::MaterialResult broken = *inputs.m_Material;
		broken.m_Version = inputs.m_Material->m_Version + 1;
		broken.m_Hlsl = "this is not a shader";
		REQUIRE(updateUntil(broken, render::MaterialProgramState::FAILED));
		// The state can change while the picture is drawn, after the status was set: one more frame shows it.
		REQUIRE(updateUntil(broken, render::MaterialProgramState::FAILED));
		CHECK_MESSAGE(panel->m_Status.starts_with("material graph: "), panel->m_Status);

		// The model cannot be read either: the status then names the error of the model, not the one of the material.
		SDL_strlcpy(panel->m_Request.m_ModelPath, "no_such_model.glb", sizeof(panel->m_Request.m_ModelPath));
		REQUIRE(updateUntil(broken, render::MaterialProgramState::FAILED));
		REQUIRE(gpu->m_ModelLoad != nullptr);

		RunFramesUntil
		(
			[&]() { updateUntil(broken, render::MaterialProgramState::FAILED); },
			[&]() { return gpu->m_ModelLoad->m_Stage == editor::ModelLoadStage::IDLE; }
		);

		CHECK_MESSAGE(panel->m_Status.starts_with("model: "), panel->m_Status);
		panel->m_Request.m_ModelPath[0] = '\0';
		REQUIRE(updateUntil(broken, render::MaterialProgramState::FAILED));
		CHECK_MESSAGE(panel->m_Status.starts_with("material graph: "), panel->m_Status);

		editor::MaterialResult repaired = *inputs.m_Material;
		repaired.m_Version = broken.m_Version + 1;
		REQUIRE(updateUntil(repaired, render::MaterialProgramState::READY));
		REQUIRE(updateUntil(repaired, render::MaterialProgramState::READY));
		CHECK_MESSAGE(panel->m_Status.empty(), panel->m_Status);
	}

	// Another document is opened: the viewer does not go on showing the material of the one before, neither while the new
	// shader compiles nor after it failed.
	void RunMaterialOfAnotherDocumentIsNotShown(const SharedInputs& inputs)
	{
		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		panel->m_Request.m_IsOrbiting = false;
		panel->m_Request.m_UsesGraphMaterial = true;
		editor::MaterialResult material = *inputs.m_Material;

		const auto update = [&]()
		{
			editor::UpdateModelViewerGPU(*gpu, editorGpu, inputs.m_Renderer, *panel, &material, nullptr, inputs.m_Jobs);
		};

		const auto isShowingGraph = [&]() { return render::IsComplete(gpu->m_Viewer.m_GraphPipelines); };

		RunFramesUntil(update, isShowingGraph);
		REQUIRE(isShowingGraph());

		// an edit of the same document keeps the last good material
		++material.m_Version;
		material.m_Hlsl = "this is not a shader";
		update();
		CHECK(isShowingGraph());

		++panel->m_MaterialDocumentSerial;
		++material.m_Version;
		update();
		CHECK_FALSE(isShowingGraph());

		RunFramesUntil
		(
			update,
			[&]() { return gpu->m_Viewer.m_GraphCompile.m_State == render::MaterialProgramState::FAILED; }
		);

		CHECK(gpu->m_Viewer.m_GraphCompile.m_State == render::MaterialProgramState::FAILED);
		CHECK_FALSE(isShowingGraph());

		// the first document again: its shader is the one that was in use before, and it is built again
		++panel->m_MaterialDocumentSerial;
		++material.m_Version;
		material.m_Hlsl = inputs.m_Material->m_Hlsl;
		RunFramesUntil(update, isShowingGraph);
		CHECK(isShowingGraph());
	}

	// A triangle under two suns: the first shines along -Z, the second straight down.
	constexpr const char* TWO_SUNS_GLTF =
		"{ \"asset\": { \"version\": \"2.0\" }, \"scene\": 0, \"scenes\": [ { \"nodes\": [ 0, 1, 2 ] } ],"
		"\"extensionsUsed\": [ \"KHR_lights_punctual\" ],"
		"\"extensions\": { \"KHR_lights_punctual\": { \"lights\": ["
		"{ \"type\": \"directional\", \"intensity\": 3 }, { \"type\": \"directional\", \"intensity\": 2 } ] } },"
		"\"nodes\": [ { \"mesh\": 0 }, { \"extensions\": { \"KHR_lights_punctual\": { \"light\": 0 } } },"
		"{ \"rotation\": [ -0.70710678, 0, 0, 0.70710678 ], \"extensions\": { \"KHR_lights_punctual\": { \"light\": 1 } } } ],"
		"\"meshes\": [ { \"primitives\": [ { \"attributes\": { \"POSITION\": 0 } } ] } ],"
		"\"accessors\": [ { \"bufferView\": 0, \"componentType\": 5126, \"count\": 3, \"type\": \"VEC3\","
		" \"min\": [ 0, 0, 0 ], \"max\": [ 1, 1, 0 ] } ],"
		"\"bufferViews\": [ { \"buffer\": 0, \"byteLength\": 36 } ],"
		"\"buffers\": [ { \"byteLength\": 36, \"uri\": \"data:application/octet-stream;base64,"
		"AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA\" } ] }";

	// The direction of the light that casts the shadow in the next picture; zero when none does.
	core::Vec3 ShadowCasterDirection(editor::ModelViewerGPU& gpu)
	{
		render::ShaderLights packed;
		render::PackLights(gpu.m_Viewer.m_Lights, packed);
		const render::LightRecord* const caster = render::FindLight(gpu.m_Viewer.m_Lights, packed.m_ShadowCaster);

		return caster != nullptr ? caster->m_Direction : core::Vec3{};
	}

	// The first sun of a file casts the shadow, whatever was shown or switched on before the file was chosen.
	void RunShadowCasterOfAModelChosenAgain(const SharedInputs& inputs)
	{
		const std::filesystem::path path = std::filesystem::temp_directory_path() / "prismlab_two_suns_test.gltf";
		std::ofstream(path, std::ios::binary | std::ios::trunc) << TWO_SUNS_GLTF;

		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		editor::ModelViewerRequest& request = panel->m_Request;
		request.m_IsOrbiting = false;

		// One frame with the file, or with the built-in model when `modelPath` is empty; both load inside the frame.
		const auto show = [&](const std::string& modelPath)
		{
			std::snprintf(request.m_ModelPath, sizeof request.m_ModelPath, "%s", modelPath.c_str());
			editor::UpdateModelViewerGPU(*gpu, editorGpu, inputs.m_Renderer, *panel, inputs.m_Material);
			CHECK(panel->m_Status == "");
		};

		show(path.string());
		REQUIRE(gpu->m_Viewer.m_ModelLights.m_Count == 2);
		REQUIRE(ShadowCasterDirection(*gpu).z < -0.9f);

		show("");
		show(path.string());
		CHECK(ShadowCasterDirection(*gpu).z < -0.9f);

		// a light of the panel that was there first
		show("");
		request.m_Lights[0].m_IsEnabled = true;
		show("");
		show(path.string());
		CHECK(ShadowCasterDirection(*gpu).z < -0.9f);

		editor::DestroyModelViewerGPU(*gpu, editorGpu);
		editor::DestroyEditorGPU(editorGpu);
		std::error_code error;
		std::filesystem::remove(path, error);
	}

	// Sends many versions of one material, each with its own shader text, faster than they compile, as a drag does in a graph
	// too large for the parameter block. A version that a later one replaced must not be compiled any more.
	void RunReplacedVersionsAreNotCompiled(const SharedInputs& inputs)
	{
		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		panel->m_Request.m_IsOrbiting = false;
		panel->m_Request.m_UsesGraphMaterial = true;
		editor::MaterialResult material = *inputs.m_Material;

		for (u32 i = 0; i < REPLACED_VERSION_COUNT; ++i)
		{
			++material.m_Version;
			material.m_Hlsl = inputs.m_Material->m_Hlsl + "\n// version " + std::to_string(i) + "\n";
			editor::UpdateModelViewerGPU(*gpu, editorGpu, inputs.m_Renderer, *panel, &material, nullptr, inputs.m_Jobs);
		}

		const auto isReady = [&]()
		{
			editor::UpdateModelViewerGPU(*gpu, editorGpu, inputs.m_Renderer, *panel, &material, nullptr, inputs.m_Jobs);

			return gpu->m_Viewer.m_GraphCompile.m_State == render::MaterialProgramState::READY;
		};

		const u64 deadline = SDL_GetTicks() + BACKGROUND_WORK_TIMEOUT_MILLISECONDS;
		bool isLastVersionReady = isReady();

		while (!isLastVersionReady && SDL_GetTicks() < deadline)
		{
			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
			isLastVersionReady = isReady();
		}

		CHECK(isLastVersionReady);
		material::ShaderService& service = editor::EnsureEditorShaderService(editorGpu);
		material::WaitIdle(service);
		const material::ShaderServiceStats stats = material::Stats(service);
		CHECK_MESSAGE(stats.m_Cancelled > 0, stats.m_Compiled, " versions compiled");
	}

	// The interface has recorded the shown texture before the viewer updates and draws it after. On a renderer without zero
	// readback a new panel size makes a new texture: the recorded one must live until the next update.
	void RunReplacedPictureOutlivesTheFrame(const SharedInputs& inputs)
	{
		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		panel->m_Request.m_IsOrbiting = false;
		editor::UpdateModelViewerGPU(*gpu, editorGpu, inputs.m_Renderer, *panel, nullptr, nullptr, inputs.m_Jobs);
		SDL_Texture* const recorded = gpu->m_Texture;
		REQUIRE(recorded != nullptr);
		REQUIRE(!gpu->m_UsesZeroReadback);
		f32 recordedWidth = 0.0f;
		REQUIRE(SDL_GetTextureSize(recorded, &recordedWidth, nullptr));
		panel->m_PanelWidth = 2 * static_cast<u32>(recordedWidth);
		panel->m_PanelHeight = panel->m_PanelWidth;

		for (u32 i = 0; i < RESIZE_FRAME_LIMIT && gpu->m_Texture == recorded; ++i)
		{
			editor::UpdateModelViewerGPU(*gpu, editorGpu, inputs.m_Renderer, *panel, nullptr, nullptr, inputs.m_Jobs);
		}

		REQUIRE(gpu->m_Texture != recorded);
		f32 widthNow = 0.0f;
		CHECK(SDL_GetTextureSize(recorded, &widthNow, nullptr)); // false: the texture is destroyed
		CHECK(widthNow == recordedWidth);
	}

	// An environment picture that is not there, then the built-in sky: the viewer stops showing the error of the first.
	void RunEnvironmentErrorIsCleared(const SharedInputs& inputs)
	{
		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		panel->m_Request.m_IsOrbiting = false;

		const auto update = [&]()
		{
			editor::UpdateModelViewerGPU(*gpu, editorGpu, inputs.m_Renderer, *panel, nullptr, nullptr, inputs.m_Jobs);
		};

		update();
		CHECK_MESSAGE(panel->m_Status.empty(), panel->m_Status);
		SDL_strlcpy(panel->m_Request.m_EnvironmentPath, "no_such_sky.hdr", sizeof(panel->m_Request.m_EnvironmentPath));
		update();
		CHECK(!panel->m_EnvironmentError.empty());

		// a model chosen later leaves the error of the environment as it is
		std::string studioPath;
		REQUIRE_MESSAGE(render::FindStudioEnvironment(studioPath, SDL_GetBasePath()), "the Assets folder above the test");
		const std::string modelPath = studioPath.substr(0, studioPath.find_last_of('/')) + "/ToyCar.glb";
		SDL_strlcpy(panel->m_Request.m_ModelPath, modelPath.c_str(), sizeof(panel->m_Request.m_ModelPath));
		update();
		REQUIRE(gpu->m_ModelLoad != nullptr);

		RunFramesUntil
		(
			[&]()
			{
				update();
				SDL_Delay(FRAME_PAUSE_MILLISECONDS);
			},
			[&]() { return gpu->m_ModelLoad->m_Stage == editor::ModelLoadStage::IDLE; }
		);

		REQUIRE(gpu->m_ModelLoad->m_Stage == editor::ModelLoadStage::IDLE);
		CHECK(!panel->m_EnvironmentError.empty());
		const std::string modelStatus = panel->m_Status; // what the import left out, such as the cameras of the file
		panel->m_Request.m_EnvironmentPath[0] = '\0';
		update();
		CHECK(panel->m_EnvironmentError.empty());
		CHECK_MESSAGE(panel->m_Status == modelStatus, panel->m_Status);
	}

	// The editor's order: ImGui records the last frame's texture, the panel updates, then the draw data renders. Runs `frame`
	// until the picture in `texture` has another size, then checks that the texture recorded before that update is still there.
	template <typename Frame>
	void CheckRecordedTextureOutlivesResize(SDL_Texture* const& texture, const Frame& frame)
	{
		f32 recordedWidth = 0.0f;
		f32 recordedHeight = 0.0f;
		REQUIRE(texture != nullptr);
		REQUIRE(SDL_GetTextureSize(texture, &recordedWidth, &recordedHeight));
		SDL_Texture* recorded = texture;
		f32 width = recordedWidth;
		f32 height = recordedHeight;

		for (int count = 0; count < STRESS_RESIZE_FRAME_COUNT && width == recordedWidth; ++count)
		{
			recorded = texture;
			frame();
			REQUIRE(texture != nullptr);
			REQUIRE(SDL_GetTextureSize(texture, &width, &height));
		}

		REQUIRE(width != recordedWidth);

		// a destroyed texture fails the query, or answers with the new size when the new one took its address
		f32 keptWidth = 0.0f;
		f32 keptHeight = 0.0f;
		const bool isRecordedAlive = SDL_GetTextureSize(recorded, &keptWidth, &keptHeight);
		CHECK_MESSAGE(isRecordedAlive, "the texture ImGui recorded before the resize is still there");
		CHECK(recorded != texture);
		CHECK(keptWidth == recordedWidth);
		CHECK(keptHeight == recordedHeight);
	}

	// The readback path of the Model Viewer and of the material preview replaces its texture when the panel's size changes.
	void RunResizeKeepsTheRecordedTexture(const SharedInputs& inputs)
	{
		constexpr u32 RESIZED_PANEL_BITS = MODEL_VIEWER_BIT | PREVIEW_BIT;

		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<Panels> panels = std::make_unique<Panels>();
		PreparePanels(*panels);

		const auto frame = [&]()
		{
			UpdatePanels(*panels, editorGpu, inputs, RESIZED_PANEL_BITS);
			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
		};

		RunFramesUntil
		(
			frame,
			[&]() { return AreDrawn(*panels, RESIZED_PANEL_BITS); }
		);

		REQUIRE(AreDrawn(*panels, RESIZED_PANEL_BITS));

		panels->m_ModelViewer.m_PanelWidth = RESIZED_PICTURE_SIDE;
		panels->m_ModelViewer.m_PanelHeight = RESIZED_PICTURE_SIDE;
		CheckRecordedTextureOutlivesResize(panels->m_ModelViewerGpu.m_Texture, frame);

		panels->m_PreviewSide = RESIZED_PICTURE_SIDE;
		CheckRecordedTextureOutlivesResize(panels->m_Preview.m_Texture, frame);

		DestroyPanels(*panels, editorGpu);
	}

	// Every edit of the material graph recompiles under the viewer's one key: a newer compile supersedes the older one, and
	// no result is kept per edit.
	void RunViewerCompileIsSuperseded(const SharedInputs& inputs)
	{
		// versions no fixed key is likely to equal
		constexpr u64 FIRST_EDIT_VERSION = 1000;

		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		panel->m_Request.m_IsOrbiting = false;
		panel->m_Request.m_UsesGraphMaterial = true;

		editor::MaterialResult first = *inputs.m_Material;
		first.m_Version = FIRST_EDIT_VERSION;
		editor::MaterialResult second = first;
		second.m_Version = FIRST_EDIT_VERSION + 1;
		second.m_Hlsl += "\n// the next edit\n";

		const auto update = [&](const editor::MaterialResult& material)
		{
			editor::UpdateModelViewerGPU(*gpu, editorGpu, inputs.m_Renderer, *panel, &material, nullptr, inputs.m_Jobs);
			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
		};

		update(first);
		update(second);
		const render::MaterialCompile& compile = gpu->m_Viewer.m_GraphCompile;

		RunFramesUntil
		(
			[&]() { update(second); },
			[&]() { return compile.m_State != render::MaterialProgramState::COMPILING; }
		);

		CHECK(compile.m_State == render::MaterialProgramState::READY);
		REQUIRE(compile.m_Service != nullptr);
		const material::ShaderKey firstVersionKey =
		{
			.m_Requester = material::ShaderRequester::MODEL_VIEWER,
			.m_Material = FIRST_EDIT_VERSION,
		};

		material::ShaderResult result;
		const bool isKeptPerVersion = material::QueryShader(*compile.m_Service, firstVersionKey, compile.m_Target, &result);

		CHECK_MESSAGE(!isKeptPerVersion, "the first edit's compile has no result of its own");
	}

	// An import the test holds back: it returns when the load tells it to stop (failed), or when the test releases it (the
	// file is then read as usual).
	struct HeldImport
	{
		const editor::ModelLoad* m_Load = nullptr;
		std::atomic<bool> m_IsStarted{ false };
		std::atomic<bool> m_IsReleased{ false };
	};

	bool ImportWhenReleased(const char* path, render::ModelAsset& model, render::GLTFReport& report, void* userData)
	{
		HeldImport& held = *static_cast<HeldImport*>(userData);
		held.m_IsStarted.store(true);
		const u64 deadline = SDL_GetTicks() + BACKGROUND_WORK_TIMEOUT_MILLISECONDS;
		bool isHeld = true;

		while (isHeld && SDL_GetTicks() < deadline)
		{
			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
			const bool isCanceled = held.m_Load->m_IsCanceled.load();
			isHeld = !isCanceled && !held.m_IsReleased.load();
		}

		const bool isReleased = held.m_IsReleased.load();

		return isReleased && editor::ImportBundledGLTF(path, model, report);
	}

	// How the choice leaves a model file that is still importing.
	enum class ImportLeftBy : u8
	{
		BUILT_IN_MODEL,
		BUILT_IN_MODEL_OVER_EDITS, // it waits for an answer about the unsaved edits, so the shown model stays
		SCENE_LOAD, // the choice goes back to the model of the Outliner scene
	};

	// The import of a model that is no longer chosen is told to stop; the model chosen again is read from the start.
	void RunUnchosenImportStops(const SharedInputs& inputs, ImportLeftBy leftBy)
	{
		std::string studioPath;
		REQUIRE_MESSAGE(render::FindStudioEnvironment(studioPath, SDL_GetBasePath()), "the Assets folder above the test");
		const std::string folder = studioPath.substr(0, studioPath.find_last_of('/'));
		const std::string shownPath = folder + "/ToyCar.glb";
		const std::string heldPath = folder + "/FlightHelmet_1k.glb";

		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		HeldImport held;
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const std::unique_ptr<editor::OutlinerPanel> outliner = std::make_unique<editor::OutlinerPanel>();
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		gpu->m_ModelLoad = std::make_unique<editor::ModelLoad>();
		gpu->m_ModelLoad->m_Import = ImportWhenReleased;
		gpu->m_ModelLoad->m_ImportUserData = &held;
		held.m_Load = gpu->m_ModelLoad.get();
		editor::ModelViewerRequest& request = panel->m_Request;
		request.m_IsOrbiting = false;

		const auto frame = [&]()
		{
			editor::UpdateModelViewerGPU
			(
				*gpu,
				editorGpu,
				inputs.m_Renderer,
				*panel,
				inputs.m_Material,
				outliner.get(),
				inputs.m_Jobs
			);

			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
		};

		const auto chooseAndShow = [&](const std::string& path)
		{
			held.m_IsReleased.store(true);
			std::snprintf(request.m_ModelPath, sizeof request.m_ModelPath, "%s", path.c_str());

			RunFramesUntil
			(
				frame,
				[&]() { return outliner->m_ModelKey == path; }
			);

			REQUIRE(outliner->m_ModelKey == path);
		};

		chooseAndShow(shownPath);
		held.m_IsReleased.store(false);
		held.m_IsStarted.store(false);
		std::snprintf(request.m_ModelPath, sizeof request.m_ModelPath, "%s", heldPath.c_str());

		RunFramesUntil
		(
			frame,
			[&]() { return held.m_IsStarted.load(); }
		);

		REQUIRE(held.m_IsStarted.load());

		if (leftBy == ImportLeftBy::SCENE_LOAD)
		{
			outliner->m_IsModelChoiceOutdated = true; // what OutlinerLoad leaves behind
		}
		else
		{
			outliner->m_HasUnsavedEdits = leftBy == ImportLeftBy::BUILT_IN_MODEL_OVER_EDITS;
			request.m_ModelPath[0] = '\0';
		}

		frame();
		REQUIRE_MESSAGE(gpu->m_ModelLoad->m_IsCanceled.load(), "the import is told to stop");

		RunFramesUntil
		(
			frame,
			[&]() { return gpu->m_ModelLoad->m_Stage == editor::ModelLoadStage::IDLE; }
		);

		REQUIRE(gpu->m_ModelLoad->m_Stage == editor::ModelLoadStage::IDLE);
		const std::string keptKey = leftBy == ImportLeftBy::BUILT_IN_MODEL ? std::string() : shownPath;
		CHECK(outliner->m_ModelKey == keptKey);

		outliner->m_HasUnsavedEdits = false;
		chooseAndShow(heldPath);
	}

	// A lost device: the viewer and the device are made again, the Outliner scene and the panel's choice stay. With the
	// choice held over unsaved edits, the model that was on screen is shown again.
	void RunRecoveryWithAHeldChoice(const SharedInputs& inputs)
	{
		std::string studioPath;
		REQUIRE_MESSAGE(render::FindStudioEnvironment(studioPath, SDL_GetBasePath()), "the Assets folder above the test");
		const std::string folder = studioPath.substr(0, studioPath.find_last_of('/'));
		const std::string shownPath = folder + "/ToyCar.glb";
		const std::string heldPath = folder + "/FlightHelmet_1k.glb";

		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const std::unique_ptr<editor::OutlinerPanel> outliner = std::make_unique<editor::OutlinerPanel>();
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		editor::ModelViewerRequest& request = panel->m_Request;
		request.m_IsOrbiting = false;

		const auto frame = [&]()
		{
			editor::UpdateModelViewerGPU
			(
				*gpu,
				editorGpu,
				inputs.m_Renderer,
				*panel,
				inputs.m_Material,
				outliner.get(),
				inputs.m_Jobs
			);

			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
		};

		std::snprintf(request.m_ModelPath, sizeof request.m_ModelPath, "%s", shownPath.c_str());

		RunFramesUntil
		(
			frame,
			[&]() { return outliner->m_ModelKey == shownPath; }
		);

		REQUIRE(outliner->m_ModelKey == shownPath);

		outliner->m_HasUnsavedEdits = true;
		std::snprintf(request.m_ModelPath, sizeof request.m_ModelPath, "%s", heldPath.c_str());

		RunFramesUntil
		(
			frame,
			[&]() { return outliner->m_IsModelChangeWaiting; }
		);

		REQUIRE(outliner->m_IsModelChangeWaiting);
		REQUIRE(gpu->m_Viewer.m_Draws.m_Count > 0u);

		// the editor's recovery: the viewer and then the device go, and the next frames make both again
		editor::DestroyModelViewerGPU(*gpu, editorGpu, inputs.m_Jobs);
		editor::DestroyEditorGPU(editorGpu);
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		frame();

		CHECK_MESSAGE(gpu->m_Viewer.m_Draws.m_Count > 0u, "the model that was on screen is uploaded again");
		CHECK(outliner->m_ModelKey == shownPath);
		CHECK(outliner->m_HasUnsavedEdits);
		CHECK(std::string(request.m_ModelPath) == heldPath);
	}

	// A model file that cannot be read is not read again by itself; picking it again in the Model list reads it again.
	void RunFailedModelPickedAgain(const SharedInputs& inputs)
	{
		constexpr int IDLE_FRAME_COUNT = 3;

		std::string studioPath;
		REQUIRE_MESSAGE(render::FindStudioEnvironment(studioPath, SDL_GetBasePath()), "the Assets folder above the test");
		const std::string folder = studioPath.substr(0, studioPath.find_last_of('/'));
		const ScopedTemporaryPath modelFile("picked_again_test_model.glb"); // before the shutdown: removed after it
		const std::string modelPath = modelFile.m_Path.string();
		std::ofstream(modelFile.m_Path, std::ios::binary) << "not a model";

		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const std::unique_ptr<editor::OutlinerPanel> outliner = std::make_unique<editor::OutlinerPanel>();
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		panel->m_Request.m_IsOrbiting = false;

		const auto frame = [&]()
		{
			editor::UpdateModelViewerGPU
			(
				*gpu,
				editorGpu,
				inputs.m_Renderer,
				*panel,
				inputs.m_Material,
				outliner.get(),
				inputs.m_Jobs
			);

			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
		};

		editor::ChooseModel(*panel, modelPath);

		RunFramesUntil
		(
			frame,
			[&]() { return panel->m_Status.starts_with("model: "); }
		);

		REQUIRE_MESSAGE(panel->m_Status.starts_with("model: "), panel->m_Status);

		std::error_code copyError;
		std::filesystem::copy_file
		(
			folder + "/ToyCar.glb",
			modelFile.m_Path,
			std::filesystem::copy_options::overwrite_existing,
			copyError
		);

		REQUIRE(!copyError);

		// the file is readable now, and nothing reads it again without a new pick
		for (int count = 0; count < IDLE_FRAME_COUNT; ++count)
		{
			frame();
		}

		CHECK_MESSAGE(panel->m_Status.starts_with("model: "), panel->m_Status);

		editor::ChooseModel(*panel, modelPath);
		frame();
		REQUIRE_MESSAGE(!panel->m_Status.starts_with("model: "), "picking the model again reads it again");

		RunFramesUntil
		(
			frame,
			[&]() { return outliner->m_ModelKey == modelPath; }
		);

		CHECK(outliner->m_ModelKey == modelPath);
	}

	// An environment that cannot be read is not read again by itself; picking it again in the list reads it again.
	void RunFailedEnvironmentPickedAgain(const SharedInputs& inputs)
	{
		constexpr int IDLE_FRAME_COUNT = 3;

		std::string studioPath;
		REQUIRE_MESSAGE(render::FindStudioEnvironment(studioPath, SDL_GetBasePath()), "the Assets folder above the test");
		const ScopedTemporaryPath imageFile("picked_again_test_environment.exr"); // before the shutdown: removed after it
		const std::string imagePath = imageFile.m_Path.string();
		std::ofstream(imageFile.m_Path, std::ios::binary) << "not an image";

		editor::EditorGPU editorGpu;
		editorGpu.m_Context = { .m_Jobs = inputs.m_Jobs };
		const std::unique_ptr<editor::ModelViewerGPU> gpu = std::make_unique<editor::ModelViewerGPU>();
		const std::unique_ptr<editor::ModelViewerPanel> panel = std::make_unique<editor::ModelViewerPanel>();
		const std::unique_ptr<editor::OutlinerPanel> outliner = std::make_unique<editor::OutlinerPanel>();
		const ScopedViewerShutdown shutdown(*gpu, editorGpu, inputs.m_Jobs);
		panel->m_Request.m_IsOrbiting = false;

		const auto frame = [&]()
		{
			editor::UpdateModelViewerGPU
			(
				*gpu,
				editorGpu,
				inputs.m_Renderer,
				*panel,
				inputs.m_Material,
				outliner.get(),
				inputs.m_Jobs
			);

			SDL_Delay(FRAME_PAUSE_MILLISECONDS);
		};

		std::snprintf(panel->m_Request.m_EnvironmentPath, editor::ASSET_PATH_CAPACITY, "%s", imagePath.c_str());

		RunFramesUntil
		(
			frame,
			[&]() { return !panel->m_EnvironmentError.empty(); }
		);

		REQUIRE(!panel->m_EnvironmentError.empty());
		// there was no environment before it: the sky lights the view, not nothing
		CHECK(!core::IsNullHandle(gpu->m_Viewer.m_SpecularCube));

		std::error_code copyError;
		std::filesystem::copy_file(studioPath, imageFile.m_Path, std::filesystem::copy_options::overwrite_existing, copyError);

		REQUIRE(!copyError);

		// the file is readable now, and nothing reads it again without a new pick
		for (int count = 0; count < IDLE_FRAME_COUNT; ++count)
		{
			frame();
		}

		CHECK(!panel->m_EnvironmentError.empty());

		++panel->m_Request.m_EnvironmentPickCount;
		frame();
		CHECK_MESSAGE(panel->m_EnvironmentError.empty(), panel->m_EnvironmentError);
	}

	// A device can be created and its shaders and DXC are there.
	bool CanDraw()
	{
		if (material::FindDXC().empty())
		{
			std::printf("SKIP: no DXC\n");

			return false;
		}

		render::Device device;

		if (!render::CreateDevice(device, {}))
		{
			std::printf("SKIP: no GPU device\n");

			return false;
		}

		char shaderDirectory[512];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		render::ShaderBlobs blobs;
		const bool hasShaders = render::LoadShaderBlobs(shaderDirectory, render::UsesSPIRVShaders(device), blobs);

		render::DestroyDevice(device);

		if (!hasShaders)
		{
			std::printf("SKIP: no compiled shaders in %s\n", shaderDirectory);
		}

		return hasShaders;
	}

	// What every test case draws from: SDL's video subsystem, a software renderer on a surface, a job system and the compiled
	// pbr material. Made on first use and kept to the end of the run (a device that had to initialise the video subsystem
	// quits it when it is destroyed, so the test holds it as the editor does).
	struct GPUTestEnvironment
	{
		bool m_IsAvailable = false; // false: a test case is skipped
		std::unique_ptr<editor::IDocument> m_Document;
		SDL_Surface* m_Surface = nullptr;
		SDL_Renderer* m_Renderer = nullptr;
		std::unique_ptr<jobs::JobSystem> m_Jobs;
		SharedInputs m_Inputs;

		GPUTestEnvironment()
		{
			std::setvbuf(stdout, nullptr, _IONBF, 0); // a crash must not swallow the progress lines
			core::SetLogSink(CountDevicesLogSink, nullptr);

			if (!SDL_Init(SDL_INIT_VIDEO))
			{
				std::printf("SKIP: no video: %s\n", SDL_GetError());

				return;
			}

			if (!CanDraw())
			{
				return;
			}

			m_Document = editor::MakeScene("pbr");

			if (m_Document != nullptr)
			{
				m_Document->Update();
			}

			m_Surface = SDL_CreateSurface(64, 64, SDL_PIXELFORMAT_RGBA32);
			m_Renderer = m_Surface != nullptr ? SDL_CreateSoftwareRenderer(m_Surface) : nullptr;
			m_Jobs = std::make_unique<jobs::JobSystem>(TEST_WORKER_COUNT);
			m_Inputs =
			{
				.m_Jobs = m_Jobs.get(),
				.m_Renderer = m_Renderer,
				.m_Material = m_Document != nullptr ? m_Document->Material() : nullptr,
			};

			m_IsAvailable = true;
		}

		~GPUTestEnvironment()
		{
			m_Jobs.reset();
			m_Document.reset();

			if (m_Renderer != nullptr)
			{
				SDL_DestroyRenderer(m_Renderer);
			}

			if (m_Surface != nullptr)
			{
				SDL_DestroySurface(m_Surface);
			}

			SDL_Quit();
		}

		GPUTestEnvironment(const GPUTestEnvironment&) = delete;
		GPUTestEnvironment& operator=(const GPUTestEnvironment&) = delete;
	};

	// The inputs of a test case, or nullptr (the case is marked skipped) when this machine cannot run it.
	const SharedInputs* FindInputs()
	{
		static const GPUTestEnvironment environment;

		if (!environment.m_IsAvailable)
		{
			engine::test::MarkTestSkipped();

			return nullptr;
		}

		REQUIRE_MESSAGE(environment.m_Inputs.m_Renderer != nullptr, "software renderer on a surface (no window)");
		const editor::MaterialResult* const material = environment.m_Inputs.m_Material;
		const bool isMaterialCompiled = material != nullptr && material->m_Version != 0;
		REQUIRE_MESSAGE(isMaterialCompiled, "the pbr scene compiles its material");

		return &environment.m_Inputs;
	}
} // namespace

TEST_CASE("SharedDeviceDrawsTheSamePicturesAsDevicesOfTheirOwn")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs == nullptr)
	{
		return;
	}

	std::printf("three panels on one EditorGPU\n");
	PanelPictures shared;
	DrawPanels(*inputs, ALL_PANEL_BITS, shared);
	PanelPictures modelViewerAlone;
	PanelPictures stressAlone;
	PanelPictures previewAlone;
	std::printf("model viewer alone\n");
	DrawPanels(*inputs, MODEL_VIEWER_BIT, modelViewerAlone);
	std::printf("stress picture alone\n");
	DrawPanels(*inputs, STRESS_BIT, stressAlone);
	std::printf("material preview alone\n");
	DrawPanels(*inputs, PREVIEW_BIT, previewAlone);
	CheckSamePicture(shared.m_ModelViewer, modelViewerAlone.m_ModelViewer, "model viewer picture");
	CheckSamePicture(shared.m_Stress, stressAlone.m_Stress, "stress picture");
	CheckSamePicture(shared.m_Preview, previewAlone.m_Preview, "material preview picture");

	const char* const folder = SDL_getenv(PICTURE_FOLDER_ENVIRONMENT);

	if (folder != nullptr && folder[0] != '\0')
	{
		SavePicture
		(
			folder,
			"model_viewer.bmp",
			shared.m_ModelViewer,
			editor::MODEL_VIEWER_PICTURE_SIZE,
			editor::MODEL_VIEWER_PICTURE_SIZE
		);

		SavePicture(folder, "stress.bmp", shared.m_Stress, editor::STRESS_PICTURE_WIDTH, editor::STRESS_PICTURE_HEIGHT);

		SavePicture(folder, "material_preview.bmp", shared.m_Preview, render::EDITOR_PREVIEW_SIZE, render::EDITOR_PREVIEW_SIZE);
	}
}

TEST_CASE("StressPictureFollowsTheAreaItIsShownAt")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunStressResize(*inputs);
	}
}

TEST_CASE("EveryPanelGetsANewTextureAfterAResetOfTheWindowRenderer")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunRendererReset(*inputs);
	}
}

TEST_CASE("NativeVulkanStressPanelResizesAndRecreatesUnderValidation")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunNativeVulkanRecreate(*inputs);
	}
}

TEST_CASE("TheBundledHelmetRendersInTheBundledCourtyard")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunBundledShowcase(*inputs);
	}
}

TEST_CASE("AModelLoadedInsideTheFrameEncodesItsTexturesOnTheWorkers")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunInFrameModelLoadUsesTheWorkers(*inputs);
	}
}

TEST_CASE("AModelLoadedInsideTheFrameUsesTheTextureCache")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunInFrameModelLoadUsesTheTextureCache(*inputs);
	}
}

TEST_CASE("ASceneLoadWinsOverAModelChosenBeforeIt")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunSceneLoadOverAChosenModel(*inputs, false);
		RunSceneLoadOverAChosenModel(*inputs, true);
	}
}

TEST_CASE("TheParticlesAndTheBloomControlsChangeTheirPictures")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunParticlesAndBloom(*inputs);
	}
}

TEST_CASE("AFailedDeviceCreationLeavesEveryPanelOnItsFallback")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunFailedDevice(*inputs);
	}
}

TEST_CASE("TheShownModelChosenAgainEndsTheQuestionAboutTheHeldOne")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunShownModelChosenAgain(*inputs);
	}
}

TEST_CASE("AHeldModelChosenAgainIsStillShown")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunHeldModelChosenAgain(*inputs);
	}
}

TEST_CASE("TheStressPanelsGPUChoiceKeepsTheCPUPathOnASoftwareRasteriser")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunStressCullOnSoftwareRasterizer(*inputs);
	}
}

TEST_CASE("AFailedModelLoadEndsTheQuestionAboutAHeldOne")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunFailedModelAfterAHeldOne(*inputs);
	}
}

TEST_CASE("ARepairedMaterialClearsTheViewersMaterialError")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunMaterialErrorIsCleared(*inputs);
	}
}

TEST_CASE("TheViewerDoesNotShowTheMaterialOfAnotherDocument")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunMaterialOfAnotherDocumentIsNotShown(*inputs);
	}
}

TEST_CASE("AMaterialVersionThatWasReplacedIsNotCompiledForTheViewer")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunReplacedVersionsAreNotCompiled(*inputs);
	}
}

TEST_CASE("AViewerPictureReplacedForANewSizeOutlivesTheFrameThatShowsIt")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunReplacedPictureOutlivesTheFrame(*inputs);
	}
}

TEST_CASE("AnEnvironmentThatLoadsClearsTheErrorOfTheOneBefore")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunEnvironmentErrorIsCleared(*inputs);
	}
}

TEST_CASE("ThePictureRecordedBeforeAResizeOutlivesTheUpdate")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunResizeKeepsTheRecordedTexture(*inputs);
	}
}

TEST_CASE("ANewerMaterialEditSupersedesTheViewersCompile")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunViewerCompileIsSuperseded(*inputs);
	}
}

TEST_CASE("AModelImportThatIsNoLongerChosenIsStopped")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunUnchosenImportStops(*inputs, ImportLeftBy::BUILT_IN_MODEL);
		RunUnchosenImportStops(*inputs, ImportLeftBy::BUILT_IN_MODEL_OVER_EDITS);
		RunUnchosenImportStops(*inputs, ImportLeftBy::SCENE_LOAD);
	}
}

TEST_CASE("TheShownModelComesBackAfterADeviceIsMadeAgainWithAHeldChoice")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunRecoveryWithAHeldChoice(*inputs);
	}
}

TEST_CASE("AModelThatFailedToLoadIsReadAgainWhenPickedAgain")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunFailedModelPickedAgain(*inputs);
	}
}

TEST_CASE("AnEnvironmentThatFailedToLoadIsReadAgainWhenPickedAgain")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunFailedEnvironmentPickedAgain(*inputs);
	}
}

TEST_CASE("TheFirstSunOfAModelCastsItsShadowWhateverWasShownBefore")
{
	const SharedInputs* const inputs = FindInputs();

	if (inputs != nullptr)
	{
		RunShadowCasterOfAModelChosenAgain(*inputs);
	}
}
