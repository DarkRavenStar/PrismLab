// Source/Editor/MSDFTextHost.cpp
// See MSDFTextHost.h.
//
// SDL contract used here:
//   - The draw texture (our atlas) is bound at fragment sampler 0.
//   - SDL's vertex shader outputs COLOR0 and TEXCOORD0.
//   - A render state's fragment uniform buffer at slot 0 reaches the shader.
//
// Native Vulkan contract (MSDFTextVulkan.h):
//   - The begin callback binds our pipeline.
//   - The draw command that follows it makes the ImGui backend bind the atlas (the texture id is its set 0 descriptor).
//   - The end callback is the backend's own reset-render-state callback.

#include "MSDFTextHost.h"

#include <cstdio>
#include <cstring>
#include <vector>

#include "SDL3/SDL.h"
#include "imgui.h"

#include "imgui_impl_vulkan.h"

#include "Core/Log.h"
#include "Jobs/JobSystem.h"
#include "Profile/Profile.h"
#include "Render/Renderer.h"
#include "Render/ShaderBlobs.h"
#include "UI/MSDFAtlasCache.h"

namespace
{

	constexpr const char* GPU_RENDERER_NAME = "gpu";
	constexpr const char* FRAGMENT_ENTRY = "PSMSDFTextSDL";
	constexpr u32 UNIFORM_SLOT = 0;

	SDL_GPUShader* CreateFragmentShader(SDL_GPUDevice* device)
	{
		char directory[512];
		render::DefaultShaderDirectory(directory, sizeof directory);
		const SDL_GPUShaderFormat formats = SDL_GetGPUShaderFormats(device);
		const bool useSpirv = (formats & SDL_GPU_SHADERFORMAT_SPIRV) != 0;
		const bool useDxil = !useSpirv && (formats & SDL_GPU_SHADERFORMAT_DXIL) != 0;

		if (!useSpirv && !useDxil)
		{
			return nullptr;
		}

		std::vector<u8> code;
		char blobName[128];
		std::snprintf(blobName, sizeof blobName, "MSDFText.%s.%s", FRAGMENT_ENTRY, useSpirv ? "spv" : "dxil");

		if (!render::ReadShaderBlob(directory, blobName, code))
		{
			CORE_LOG_WARNING("MSDF text: shader blob not found in %s (build the prismlab_render_shaders target)", directory);

			return nullptr;
		}

		SDL_GPUShaderCreateInfo info = {};
		info.code = code.data();
		info.code_size = code.size();
		info.entrypoint = FRAGMENT_ENTRY;
		info.format = useSpirv ? SDL_GPU_SHADERFORMAT_SPIRV : SDL_GPU_SHADERFORMAT_DXIL;
		info.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
		info.num_samplers = 1;
		info.num_uniform_buffers = 1;

		return SDL_CreateGPUShader(device, &info);
	}

	const editor::MSDFTextHost* HostOf(const ImDrawCmd* command)
	{
		return static_cast<const editor::MSDFTextHost*>
		(
			static_cast<const ui::MSDFTextBackend*>(command->UserCallbackData)->m_HostData
		);
	}

	void BeginMSDF(const ImDrawList* drawList, const ImDrawCmd* command)
	{
		MARK_UNUSED(drawList);
		const editor::MSDFTextHost* host = HostOf(command);

		if (!SDL_SetGPURenderState(host->m_Renderer, host->m_State))
		{
			CORE_LOG_WARNING("MSDF text: SDL_SetGPURenderState failed: %s", SDL_GetError());
		}
	}

	void EndMSDF(const ImDrawList* drawList, const ImDrawCmd* command)
	{
		MARK_UNUSED(drawList);
		const editor::MSDFTextHost* host = HostOf(command);
		SDL_SetGPURenderState(host->m_Renderer, nullptr);
	}

	// Switches the ImGui Vulkan backend to the MSDF pipeline for the draw commands that follow. The render state and the draw data are
	// only valid while the backend records the draw data, which is when it calls this.
	void BeginMSDFVulkan(const ImDrawList* drawList, const ImDrawCmd* command)
	{
		MARK_UNUSED(drawList);
		const editor::MSDFTextHost* host = HostOf(command);
		const ImGui_ImplVulkan_RenderState* state = ImGui_ImplVulkan_GetRenderState();
		const ImDrawData* drawData = ImGui::GetDrawData();

		if (state != nullptr && drawData != nullptr && host->m_Vulkan.m_IsReady)
		{
			editor::RecordMSDFVulkanBegin(host->m_Vulkan, *state, *drawData);
		}
	}

	// Frees the texture, the render state and the sheet's pixels, and forgets the fonts.
	void ReleaseSheet(editor::MSDFTextHost& host)
	{
		if (host.m_State != nullptr)
		{
			SDL_DestroyGPURenderState(host.m_State);
		}

		if (host.m_Texture != nullptr)
		{
			SDL_DestroyTexture(host.m_Texture);
		}

		host.m_State = nullptr;
		host.m_Texture = nullptr;
		host.m_Sheet = ui::MSDFAtlas{};

		for (editor::MSDFHostFont& font : host.m_Fonts)
		{
			font = editor::MSDFHostFont{};
		}
	}

	// The sheet as one linear RGBA8 texture. False (nothing left allocated here) when SDL refuses it.
	bool CreateSheetTexture(editor::MSDFTextHost& host)
	{
		host.m_Texture = SDL_CreateTexture
		(
			host.m_Renderer,
			SDL_PIXELFORMAT_RGBA32,
			SDL_TEXTUREACCESS_STATIC,
			static_cast<int>(host.m_Sheet.m_Width),
			static_cast<int>(host.m_Sheet.m_Height)
		);

		if (host.m_Texture == nullptr)
		{
			return false;
		}

		const bool isUploaded = SDL_UpdateTexture
		(
			host.m_Texture,
			nullptr,
			host.m_Sheet.m_Pixels.data(),
			static_cast<int>(host.m_Sheet.m_Width * 4)
		);

		if (!isUploaded)
		{
			return false;
		}

		SDL_SetTextureScaleMode(host.m_Texture, SDL_SCALEMODE_LINEAR);
		SDL_SetTextureBlendMode(host.m_Texture, SDL_BLENDMODE_BLEND);

		return true;
	}

	// The one render state and its uniforms: the sheet's size and the style are the same for every font (the fonts share
	// pixels per em and field range, which ui::PackMSDFAtlases checks).
	bool CreateSheetState(editor::MSDFTextHost& host, const ui::TextStyle& style)
	{
		SDL_GPURenderStateCreateInfo stateInfo = {};
		stateInfo.fragment_shader = host.m_Shader;
		host.m_State = SDL_CreateGPURenderState(host.m_Renderer, &stateInfo);

		if (host.m_State == nullptr)
		{
			return false;
		}

		const ui::TextUniforms uniforms = ui::BuildTextUniforms(host.m_Sheet, style);

		return SDL_SetGPURenderStateFragmentUniforms(host.m_State, UNIFORM_SLOT, &uniforms, sizeof uniforms);
	}

	// The folder the atlas cache files live in: the caller's, or (nullptr) the per-user preference folder, created when missing.
	// Path() is "" without a folder, which makes BuildMSDFAtlasCached bake without files.
	class PreferenceFolder
	{
	public:
		explicit PreferenceFolder(const char* given)
		{
			if (given == nullptr)
			{
				m_Owned = SDL_GetPrefPath("PrismLab", "PrismLab");
				m_Path = m_Owned != nullptr ? m_Owned : "";
			}
			else
			{
				m_Path = given;

				if (given[0] != '\0')
				{
					MARK_UNUSED(SDL_CreateDirectory(given));
				}
			}
		}

		~PreferenceFolder()
		{
			SDL_free(m_Owned);
		}

		PreferenceFolder(const PreferenceFolder&) = delete;
		PreferenceFolder& operator=(const PreferenceFolder&) = delete;

		const char* Path() const
		{
			return m_Path;
		}

	private:
		char* m_Owned = nullptr;
		const char* m_Path = "";
	};

	// What a font's canvas backend draws with: the texture id the draw commands carry and the two callbacks around them.
	struct BackendBinding
	{
		ImTextureID m_Texture = 0;
		ImDrawCallback m_Begin = nullptr;
		ImDrawCallback m_End = nullptr;
	};

	// Points the ImGui backend of a built font at the shared texture, callbacks and host.
	void ConnectFontBackend
	(
		editor::MSDFTextHost& host,
		editor::MSDFHostFont& font,
		const ui::TextStyle& style,
		const BackendBinding& binding
	)
	{
		font.m_Backend.m_Atlas = &font.m_Atlas;
		font.m_Backend.m_AtlasTexture = binding.m_Texture;
		font.m_Backend.m_BeginCallback = binding.m_Begin;
		font.m_Backend.m_EndCallback = binding.m_End;
		font.m_Backend.m_Style = style;
		font.m_Backend.m_HostData = &host;
	}

	// Bakes (or loads) the atlas of every font that has bytes and packs the built ones into host.m_Sheet. `isBuilt` says which fonts
	// made it. False when no font did or the pack fails.
	bool BuildSheet
	(
		editor::MSDFTextHost& host,
		const editor::MSDFFontBytes (&fonts)[editor::MSDF_FONT_COUNT],
		jobs::JobSystem* jobs,
		core::Allocator allocator,
		const char* cacheDirectory,
		bool (&isBuilt)[editor::MSDF_FONT_COUNT]
	)
	{
		ui::MSDFAtlas* builtAtlases[editor::MSDF_FONT_COUNT] = {};
		u32 builtCount = 0;
		// the whole bake-or-load of every font: the wall time of this start-up step, cold or warm
		PROFILE_ZONE("ui.msdf_atlas_init");
		const PreferenceFolder preferences(cacheDirectory);

		for (u32 i = 0; i < editor::MSDF_FONT_COUNT; ++i)
		{
			// a font that cannot be built stays on ImGui's bitmap glyphs
			isBuilt[i] = fonts[i].m_Data != nullptr &&
				ui::BuildMSDFAtlasCached
				(
					fonts[i].m_Data,
					fonts[i].m_Size,
					ui::FontSettings{},
					jobs,
					host.m_Fonts[i].m_Atlas,
					allocator,
					preferences.Path(),
					i
				);

			if (isBuilt[i])
			{
				builtAtlases[builtCount++] = &host.m_Fonts[i].m_Atlas;
			}
		}

		if (builtCount == 0)
		{
			return false;
		}

		return ui::PackMSDFAtlases(builtAtlases, builtCount, host.m_Sheet);
	}

	void ConnectBuiltFonts
	(
		editor::MSDFTextHost& host,
		const ui::TextStyle& style,
		const bool (&isBuilt)[editor::MSDF_FONT_COUNT],
		const BackendBinding& binding
	)
	{
		for (u32 i = 0; i < editor::MSDF_FONT_COUNT; ++i)
		{
			if (isBuilt[i])
			{
				ConnectFontBackend(host, host.m_Fonts[i], style, binding);
			}
		}
	}
} // namespace

namespace editor
{
	bool InitializeMSDFTextHost
	(
		editor::MSDFTextHost& host,
		SDL_Renderer* renderer,
		const MSDFFontBytes (&fonts)[MSDF_FONT_COUNT],
		const ui::TextStyle& style,
		jobs::JobSystem* jobs,
		core::Allocator allocator,
		const char* cacheDirectory
	)
	{
		host = editor::MSDFTextHost{};

		if (renderer == nullptr)
		{
			return false;
		}

		const char* name = SDL_GetRendererName(renderer);

		if (name == nullptr)
		{
			return false;
		}

		const bool isGpuRenderer = std::strcmp(name, GPU_RENDERER_NAME) == 0;

		if (!isGpuRenderer)
		{
			return false;
		}

		host.m_Renderer = renderer;
		host.m_Device = static_cast<SDL_GPUDevice*>
		(
			SDL_GetPointerProperty(SDL_GetRendererProperties(renderer), SDL_PROP_RENDERER_GPU_DEVICE_POINTER, nullptr)
		);

		host.m_Shader = host.m_Device != nullptr ? CreateFragmentShader(host.m_Device) : nullptr;

		if (host.m_Shader == nullptr)
		{
			ShutdownMSDFTextHost(host);

			return false;
		}

		bool isBuilt[MSDF_FONT_COUNT] = {};
		bool isSheetReady = BuildSheet(host, fonts, jobs, allocator, cacheDirectory, isBuilt);

		if (isSheetReady)
		{
			isSheetReady = CreateSheetTexture(host);
		}

		if (isSheetReady)
		{
			isSheetReady = CreateSheetState(host, style);
		}

		if (!isSheetReady)
		{
			ShutdownMSDFTextHost(host);

			return false;
		}

		const BackendBinding binding =
		{
			.m_Texture = reinterpret_cast<ImTextureID>(host.m_Texture),
			.m_Begin = BeginMSDF,
			.m_End = EndMSDF,
		};

		ConnectBuiltFonts(host, style, isBuilt, binding);

		host.m_IsActive = true;

		return true;
	}

	bool InitializeMSDFTextHostVulkan
	(
		editor::MSDFTextHost& host,
		const render::VulkanPresentationHandles& handles,
		VkFormat colorFormat,
		SurfaceRotation rotation,
		const MSDFFontBytes (&fonts)[MSDF_FONT_COUNT],
		const ui::TextStyle& style,
		jobs::JobSystem* jobs,
		core::Allocator allocator,
		const char* cacheDirectory
	)
	{
		host = editor::MSDFTextHost{};
		bool isBuilt[MSDF_FONT_COUNT] = {};
		bool isReady = BuildSheet(host, fonts, jobs, allocator, cacheDirectory, isBuilt);

		if (isReady)
		{
			isReady = CreateMSDFVulkanText(host.m_Vulkan, handles, colorFormat, rotation, host.m_Sheet, style);
		}

		if (!isReady)
		{
			ShutdownMSDFTextHost(host);

			return false;
		}

		// the reset callback is the backend's own; its ImGui context and Vulkan backend are alive here
		const BackendBinding binding =
		{
			.m_Texture = reinterpret_cast<ImTextureID>(host.m_Vulkan.m_AtlasDescriptor),
			.m_Begin = BeginMSDFVulkan,
			.m_End = ImGui::GetPlatformIO().DrawCallback_ResetRenderState,
		};

		ConnectBuiltFonts(host, style, isBuilt, binding);
		host.m_IsActive = true;

		return true;
	}

	bool SyncMSDFTextVulkanSwapchain(editor::MSDFTextHost& host, VkFormat colorFormat, editor::SurfaceRotation rotation)
	{
		if (!host.m_Vulkan.m_IsReady)
		{
			return true;
		}

		const bool isReady = RecreateMSDFVulkanPipeline(host.m_Vulkan, colorFormat, rotation);

		// Without a pipeline the pass records nothing, and the quads of the connected fonts would be drawn by the plain ImGui
		// pipeline, which reads the distance field as a colour: the fonts go back to the normal text until the host is rebuilt.
		if (!isReady)
		{
			host.m_IsActive = false;
		}

		return isReady;
	}

	void ShutdownMSDFTextHost(editor::MSDFTextHost& host)
	{
		ReleaseSheet(host);
		DestroyMSDFVulkanText(host.m_Vulkan);

		if (host.m_Shader != nullptr && host.m_Device != nullptr)
		{
			SDL_ReleaseGPUShader(host.m_Device, host.m_Shader);
		}

		host.m_Shader = nullptr;
		host.m_IsActive = false;
	}

	const ui::MSDFTextBackend* MSDFBackend(const editor::MSDFTextHost& host, u32 index)
	{
		if (!host.m_IsActive || index >= MSDF_FONT_COUNT || host.m_Fonts[index].m_Backend.m_BeginCallback == nullptr)
		{
			return nullptr;
		}

		return &host.m_Fonts[index].m_Backend;
	}
} // namespace editor
