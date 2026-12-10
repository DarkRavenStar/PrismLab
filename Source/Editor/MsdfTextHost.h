// Source/Editor/MsdfTextHost.h
// Editor side of the crisp canvas text: builds the MSDF atlases of the bundled fonts, uploads them as SDL textures and gives the canvas
// (ui::Fonts::m_MsdfRegular and its siblings) backends whose draw callbacks switch SDL's GPU renderer to the MSDF fragment shader
// (Source/Render/Shaders/MsdfText.hlsl, entry PSMsdfTextSdl) through SDL_GPURenderState and back.
// Only the renderer named "gpu" can do this; every other renderer keeps ImGui's bitmap glyphs (InitMsdfTextHost returns false).
// The editor starts the GPU renderer with `--renderer gpu`.

#pragma once

#include "UI/MsdfCanvasText.h"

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

	// One font's MSDF state; the backend's m_HostData points back here so the draw callbacks find the renderer and the render state.
	struct MsdfHostFont
	{
		ui::MsdfTextBackend m_Backend;
		ui::MsdfAtlas m_Atlas;
		SDL_Renderer* m_Renderer = nullptr;
		SDL_Texture* m_Texture = nullptr;
		SDL_GPURenderState* m_State = nullptr;
	};

	struct MsdfTextHost
	{
		MsdfHostFont m_Fonts[MSDF_FONT_COUNT];
		SDL_GPUDevice* m_Device = nullptr;
		SDL_GPUShader* m_Shader = nullptr;
		bool m_IsActive = false;
	};

	// Builds the atlases (in parallel on `jobs`, nullptr = on this thread), the textures and the render states. A font whose
	// atlas, texture or state fails is released and stays on bitmap glyphs. False (nothing is left allocated) when the renderer
	// is not "gpu", the shader is missing or no font could be set up.
	bool InitMsdfTextHost
	(
		MsdfTextHost& host,
		SDL_Renderer* renderer,
		const MsdfFontBytes (&fonts)[MSDF_FONT_COUNT],
		const ui::TextStyle& style,
		jobs::JobSystem* jobs
	);

	void ShutdownMsdfTextHost(MsdfTextHost& host);

	// The backend of font `index` (0 regular, 1 bold, 2 monospace), or nullptr when the host is not active.
	const ui::MsdfTextBackend* MsdfBackend(const MsdfTextHost& host, u32 index);
} // namespace editor
