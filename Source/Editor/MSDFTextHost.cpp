// Source/Editor/MSDFTextHost.cpp
// See MSDFTextHost.h. SDL contract used here: the draw texture (our atlas) is bound at fragment sampler 0, SDL's vertex shader outputs
// COLOR0 and TEXCOORD0, and a render state's fragment uniform buffer at slot 0 reaches the shader.
#include "MSDFTextHost.h"

#include <cstdio>
#include <cstring>
#include <vector>

#include "SDL3/SDL.h"

#include "Core/Log.h"
#include "Jobs/JobSystem.h"
#include "Profile/Profile.h"
#include "Render/Renderer.h"
#include "Render/ShaderBlobs.h"
#include "UI/MSDFAtlasCache.h"

namespace
{
	using editor::MSDFHostFont;
	using editor::MSDFTextHost;

	constexpr const char* GPU_RENDERER_NAME = "gpu";
	constexpr const char* FRAGMENT_ENTRY = "PSMsdfTextSdl";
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
		std::snprintf
		(
			blobName,
			sizeof blobName,
			"MSDFText.%s.%s",
			FRAGMENT_ENTRY,
			useSpirv ? "spv" : "dxil"
		);

		if (!render::ReadShaderBlob(directory, blobName, code))
		{
			CORE_LOG_WARNING
			(
				"MSDF text: shader blob not found in %s (build the prismlab_render_shaders target)",
				directory
			);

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

	const MSDFTextHost* HostOf(const ImDrawCmd* command)
	{
		return static_cast<const MSDFTextHost*>
		(
			static_cast<const ui::MSDFTextBackend*>(command->UserCallbackData)->m_HostData
		);
	}

	void BeginMSDF(const ImDrawList* drawList, const ImDrawCmd* command)
	{
		MARK_UNUSED(drawList);
		const MSDFTextHost* host = HostOf(command);

		if (!SDL_SetGPURenderState(host->m_Renderer, host->m_State))
		{
			CORE_LOG_WARNING("MSDF text: SDL_SetGPURenderState failed: %s", SDL_GetError());
		}
	}

	void EndMSDF(const ImDrawList* drawList, const ImDrawCmd* command)
	{
		MARK_UNUSED(drawList);
		const MSDFTextHost* host = HostOf(command);
		SDL_SetGPURenderState(host->m_Renderer, nullptr);
	}

	// Frees the texture, the render state and the sheet's pixels, and forgets the fonts.
	void ReleaseSheet(MSDFTextHost& host)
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

		for (MSDFHostFont& font : host.m_Fonts)
		{
			font = MSDFHostFont{};
		}
	}

	// The sheet as one linear RGBA8 texture. False (nothing left allocated here) when SDL refuses it.
	bool CreateSheetTexture(MSDFTextHost& host)
	{
		host.m_Texture = SDL_CreateTexture
		(
			host.m_Renderer,
			SDL_PIXELFORMAT_RGBA32,
			SDL_TEXTUREACCESS_STATIC,
			static_cast<int>(host.m_Sheet.m_Width),
			static_cast<int>(host.m_Sheet.m_Height)
		);

		if (host.m_Texture == nullptr ||
			!SDL_UpdateTexture
			(
				host.m_Texture,
				nullptr,
				host.m_Sheet.m_Pixels.data(),
				static_cast<int>(host.m_Sheet.m_Width * 4)
			))
		{
			return false;
		}

		SDL_SetTextureScaleMode(host.m_Texture, SDL_SCALEMODE_LINEAR);
		SDL_SetTextureBlendMode(host.m_Texture, SDL_BLENDMODE_BLEND);

		return true;
	}

	// The one render state and its uniforms: the sheet's size and the style are the same for every font (the fonts share
	// pixels per em and field range, which ui::PackMSDFAtlases checks).
	bool CreateSheetState(MSDFTextHost& host, const ui::TextStyle& style)
	{
		SDL_GPURenderStateCreateInfo stateInfo = {};
		stateInfo.fragment_shader = host.m_Shader;
		host.m_State = SDL_CreateGPURenderState(host.m_Renderer, &stateInfo);

		if (host.m_State == nullptr)
		{
			return false;
		}

		const ui::TextUniforms uniforms = ui::BuildTextUniforms(host.m_Sheet, style);

		return SDL_SetGPURenderStateFragmentUniforms
		(
			host.m_State,
			UNIFORM_SLOT,
			&uniforms,
			sizeof uniforms
		);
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

	// Points the ImGui backend of a built font at the shared texture, callbacks and host.
	void ConnectFontBackend(MSDFTextHost& host, MSDFHostFont& font, const ui::TextStyle& style)
	{
		font.m_Backend.m_Atlas = &font.m_Atlas;
		font.m_Backend.m_AtlasTexture = reinterpret_cast<ImTextureID>(host.m_Texture);
		font.m_Backend.m_BeginCallback = BeginMSDF;
		font.m_Backend.m_EndCallback = EndMSDF;
		font.m_Backend.m_Style = style;
		font.m_Backend.m_HostData = &host;
	}
} // namespace

namespace editor
{
	bool InitMSDFTextHost(
		MSDFTextHost& host,
		SDL_Renderer* renderer,
		const MSDFFontBytes (&fonts)[MSDF_FONT_COUNT],
		const ui::TextStyle& style,
		jobs::JobSystem* jobs,
		const char* cacheDirectory
	)
	{
		host = MSDFTextHost{};

		if (renderer == nullptr)
		{
			return false;
		}

		const char* name = SDL_GetRendererName(renderer);

		if (name == nullptr || std::strcmp(name, GPU_RENDERER_NAME) != 0)
		{
			return false;
		}

		host.m_Renderer = renderer;
		host.m_Device = static_cast<SDL_GPUDevice*>(SDL_GetPointerProperty
		(
			SDL_GetRendererProperties(renderer),
			SDL_PROP_RENDERER_GPU_DEVICE_POINTER,
			nullptr
		));

		host.m_Shader = host.m_Device != nullptr ? CreateFragmentShader(host.m_Device) : nullptr;

		if (host.m_Shader == nullptr)
		{
			ShutdownMSDFTextHost(host);

			return false;
		}

		ui::MSDFAtlas* builtAtlases[MSDF_FONT_COUNT] = {};
		bool isBuilt[MSDF_FONT_COUNT] = {};
		u32 builtCount = 0;
		// the whole bake-or-load of every font: the wall time of this start-up step, cold or warm
		PROFILE_ZONE("ui.msdf_atlas_init");
		const PreferenceFolder preferences(cacheDirectory);

		for (u32 i = 0; i < MSDF_FONT_COUNT; ++i)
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
							 core::HeapAllocator(),
							 preferences.Path(),
							 i
				);

			if (isBuilt[i])
			{
				builtAtlases[builtCount++] = &host.m_Fonts[i].m_Atlas;
			}
		}

		bool isSheetReady = builtCount > 0;

		if (isSheetReady)
		{
			isSheetReady = ui::PackMSDFAtlases(builtAtlases, builtCount, host.m_Sheet);
		}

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

		for (u32 i = 0; i < MSDF_FONT_COUNT; ++i)
		{
			if (isBuilt[i])
			{
				ConnectFontBackend(host, host.m_Fonts[i], style);
			}
		}

		host.m_IsActive = true;

		return true;
	}

	void ShutdownMSDFTextHost(MSDFTextHost& host)
	{
		ReleaseSheet(host);

		if (host.m_Shader != nullptr && host.m_Device != nullptr)
		{
			SDL_ReleaseGPUShader(host.m_Device, host.m_Shader);
		}

		host.m_Shader = nullptr;
		host.m_IsActive = false;
	}

	const ui::MSDFTextBackend* MSDFBackend(const MSDFTextHost& host, u32 index)
	{
		if (!host.m_IsActive || index >= MSDF_FONT_COUNT ||
			host.m_Fonts[index].m_Backend.m_BeginCallback == nullptr)
		{
			return nullptr;
		}

		return &host.m_Fonts[index].m_Backend;
	}
} // namespace editor
