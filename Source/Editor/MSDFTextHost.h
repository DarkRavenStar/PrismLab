// Source/Editor/MSDFTextHost.h
// Editor side of the crisp canvas text: builds the MSDF atlases of the bundled fonts, packs them into one sheet, uploads it as one SDL texture and gives the canvas
// (ui::Fonts::m_MsdfRegular and its siblings) backends whose draw callbacks switch SDL's GPU renderer to the MSDF fragment shader
// (Source/Render/Shaders/MSDFText.hlsl, entry PSMsdfTextSdl) through SDL_GPURenderState and back.
// Only the renderer named "gpu" can do this; every other renderer keeps ImGui's bitmap glyphs (InitMsdfTextHost returns false).
// The editor starts the GPU renderer with `--renderer gpu`.

#pragma once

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

	struct MsdfFontBytes
	{
		const void* m_Data = nullptr;
		size_t m_Size = 0;
	};

	// One font's MSDF state. Its atlas keeps the glyph tables only: the pixels of all fonts live in MSDFTextHost::m_Sheet.
	struct MsdfHostFont
	{
		ui::MsdfTextBackend m_Backend;
		ui::MsdfAtlas m_Atlas;
	};

	// All fonts share ONE texture (the sheet: the fonts' atlases stacked, ui::PackMSDFAtlases) and ONE SDL render state, so the
	// text of every font draws between a single begin callback and a single end callback (UI/MSDFCanvasText.h batches by that).
	// The backends' m_HostData points at the host, which the draw callbacks read.
	struct MSDFTextHost
	{
		MsdfHostFont m_Fonts[MSDF_FONT_COUNT];
		ui::MsdfAtlas m_Sheet;
		SDL_Renderer* m_Renderer = nullptr;
		SDL_Texture* m_Texture = nullptr;
		SDL_GPURenderState* m_State = nullptr;
		SDL_GPUDevice* m_Device = nullptr;
		SDL_GPUShader* m_Shader = nullptr;
		bool m_IsActive = false;
	};

	// Builds the atlases (in parallel on `jobs`, nullptr = on this thread), packs them into one sheet, makes the texture and the
	// render state. A font whose atlas fails stays on bitmap glyphs. False (nothing is left allocated) when the renderer is not
	// "gpu", the shader is missing, no font could be built or the sheet, texture or state fails.
	bool InitMsdfTextHost
	(
		MSDFTextHost& host,
		SDL_Renderer* renderer,
		const MsdfFontBytes (&fonts)[MSDF_FONT_COUNT],
		const ui::TextStyle& style,
		jobs::JobSystem* jobs
	);

	void ShutdownMsdfTextHost(MSDFTextHost& host);

	// The backend of font `index` (0 regular, 1 bold, 2 monospace), or nullptr when the host is not active.
	const ui::MsdfTextBackend* MsdfBackend(const MSDFTextHost& host, u32 index);
} // namespace editor
