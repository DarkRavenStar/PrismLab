// Source/Render/Ui/SdlTextureUpload.h
// Bridge from a rendered preview to the editor: copies RGBA8 pixels (RenderPreview, readback) into an SDL_Texture of the
// SDL_Renderer that the ImGui backend draws with. The editor stores the texture pointer in ViewportSlot::m_Texture.
#pragma once

#include "Core/BasicTypes.h"

struct SDL_Renderer;
struct SDL_Texture;

namespace render
{
	// Creates `texture` on first use and recreates it when the size changes, then uploads `rgba` (width x height x 4, top row
	// first). Returns false when SDL fails. The caller destroys the texture with SDL_DestroyTexture.
	bool UploadRgbaToSdlTexture(SDL_Renderer* renderer, SDL_Texture*& texture, const u8* rgba, u32 width, u32 height);
} // namespace render
