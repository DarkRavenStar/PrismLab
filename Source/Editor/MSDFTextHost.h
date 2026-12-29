// Source/Editor/MSDFTextHost.h
// Editor side of the crisp canvas text.
//
// What it does:
//   - Builds the MSDF atlases of the bundled fonts, packs them into one sheet and uploads it as one SDL texture.
//   - Gives the canvas (ui::Fonts::m_MSDFRegular and its siblings) backends for the text.
//   - Their draw callbacks switch SDL's GPU renderer to the MSDF fragment shader and back, through SDL_GPURenderState.
//   - The shader is Source/Render/Shaders/MSDFText.hlsl, entry PSMSDFTextSDL.
//
// Per renderer:
//   - The renderer named "gpu" does this through SDL (InitializeMSDFTextHost, `--renderer gpu`).
//   - The unified native Vulkan editor (`--renderer vulkan-native`) uses its own pipeline between two ImGui draw commands.
//   - That one is InitializeMSDFTextHostVulkan, in MSDFTextVulkan.h.
//   - Every other renderer keeps ImGui's bitmap glyphs (both Initialize functions return false).

#pragma once

#include "Core/Allocator.h"
#include "Editor/MSDFTextVulkan.h"
#include "UI/MSDFCanvasText.h"

struct SDL_Renderer;
struct SDL_Texture;
struct SDL_GPURenderState;
struct SDL_GPUShader;
struct SDL_GPUDevice;

namespace jobs
{
	struct JobSystem;
}

namespace editor
{
	inline constexpr u32 MSDF_FONT_COUNT = 3; // regular, bold, monospace

	struct MSDFFontBytes
	{
		const void* m_Data = nullptr;
		size_t m_Size = 0;
	};

	// One font's MSDF state. Its atlas keeps the glyph tables only: the pixels of all fonts live in MSDFTextHost::m_Sheet.
	struct MSDFHostFont
	{
		ui::MSDFTextBackend m_Backend;
		ui::MSDFAtlas m_Atlas;
	};

	// All fonts share one texture (the sheet: the fonts' atlases stacked, ui::PackMSDFAtlases) and one SDL render state, so
	// the text of every font draws between a single begin callback and a single end callback (UI/MSDFCanvasText.h batches by
	// that). The backends' m_HostData points at the host, which the draw callbacks read.
	struct MSDFTextHost
	{
		MSDFHostFont m_Fonts[MSDF_FONT_COUNT];
		ui::MSDFAtlas m_Sheet;
		SDL_Renderer* m_Renderer = nullptr;
		SDL_Texture* m_Texture = nullptr;
		SDL_GPURenderState* m_State = nullptr;
		SDL_GPUDevice* m_Device = nullptr;
		SDL_GPUShader* m_Shader = nullptr;
		// the native Vulkan resources (the atlas image, uniforms and pipeline); m_IsReady only when the Vulkan path is the active one
		MSDFVulkanText m_Vulkan;
		bool m_IsActive = false;
	};

	// Builds the atlases (in parallel on `jobs`, nullptr = on this thread), packs them into one sheet, makes the texture and the
	// render state. A font whose atlas fails stays on bitmap glyphs. False (nothing is left allocated) when the renderer is not
	// "gpu", the shader is missing, no font could be built or the sheet, texture or state fails.
	// Each baked atlas is kept in `cacheDirectory` (ui::BuildMSDFAtlasCached), so the next start loads instead of baking:
	// nullptr = the per-user preference folder (SDL_GetPrefPath), "" = no cache files.
	bool InitializeMSDFTextHost
	(
		MSDFTextHost& host,
		SDL_Renderer* renderer,
		const MSDFFontBytes (&fonts)[MSDF_FONT_COUNT],
		const ui::TextStyle& style,
		jobs::JobSystem* jobs,
		core::Allocator allocator,
		const char* cacheDirectory = nullptr
	);

	// The same on the native Vulkan editor: the text is drawn by Shaders/MSDFTextImGui.hlsl through draw callbacks that switch the
	// ImGui Vulkan backend's pipeline. Call it once the Vulkan device and the ImGui Vulkan backend are initialised
	// (InitializeVulkanUIHost), and ShutdownMSDFTextHost BEFORE ShutdownVulkanUIHost. `colorFormat` is the swapchain format and
	// `rotation` its turn (VulkanPreRotation.h).
	// The same fallback rules as InitializeMSDFTextHost: false leaves nothing allocated and the bitmap glyphs stay.
	bool InitializeMSDFTextHostVulkan
	(
		MSDFTextHost& host,
		const render::VulkanPresentationHandles& handles,
		VkFormat colorFormat,
		SurfaceRotation rotation,
		const MSDFFontBytes (&fonts)[MSDF_FONT_COUNT],
		const ui::TextStyle& style,
		jobs::JobSystem* jobs,
		core::Allocator allocator,
		const char* cacheDirectory = nullptr
	);

	// Rebuilds the Vulkan pipeline when the swapchain format or turn changed; call before the UI frame is recorded. A no-op (true)
	// on other hosts. False when the pipeline could not be rebuilt: the caller must stop using the canvas backends
	// (ui::SetMSDFText with nullptrs) before the next frame.
	bool SyncMSDFTextVulkanSwapchain(MSDFTextHost& host, VkFormat colorFormat, SurfaceRotation rotation);

	// Call before destroying the renderer or the Vulkan device and ImGui backend; borrowed backends become invalid.
	void ShutdownMSDFTextHost(MSDFTextHost& host);

	// The backend of font `index` (0 regular, 1 bold, 2 monospace), or nullptr when the host is not active.
	const ui::MSDFTextBackend* MSDFBackend(const MSDFTextHost& host, u32 index);
} // namespace editor
