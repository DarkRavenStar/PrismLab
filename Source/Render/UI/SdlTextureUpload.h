// Source/Render/UI/SdlTextureUpload.h
// Bridge from a rendered preview to the editor: copies RGBA8 pixels (RenderPreview, readback) into an SDL_Texture of the
// SDL_Renderer that the ImGui backend draws with. The editor stores the texture pointer in ViewportSlot::m_Texture.
// Zero readback: when the SDL_Renderer is SDL's "gpu" renderer and the render::Device adopted its SDL_GPUDevice
// (DeviceDesc::m_ExternalSdlGpuDevice), WrapSdlGpuTexture hands the device's colour target itself to the renderer instead:
// no download, no staging copy, no SDL_UpdateTexture.

#pragma once

#include "Core/BasicTypes.h"

struct SDL_GPUDevice;
struct SDL_GPUTexture;
struct SDL_Renderer;
struct SDL_Texture;

namespace render
{
	// Creates `texture` on first use and recreates it when the size changes, then uploads `rgba` (width x height x 4, top row
	// first). Returns false when SDL fails. The caller destroys the texture with SDL_DestroyTexture.
	bool UploadRgbaToSdlTexture
	(
		SDL_Renderer* renderer,
		SDL_Texture*& texture,
		const u8* rgba,
		u32 width,
		u32 height
	);

	// UploadRgbaToSdlTexture for a texture ImGui may still draw this frame. The editor records ImGui::Image with the texture of
	// the last frame (DrawWorkspace) before the panels update and renders the draw data after, so a texture replaced for a new
	// size must outlive that render: it moves to `retiredTexture` instead of being destroyed. Call ReleaseRetiredSdlTexture
	// once the frame that recorded it has been rendered (at the next update). An unreleased retired texture is destroyed here.
	bool UploadRgbaToSdlTextureDeferringOld
	(
		SDL_Renderer* renderer,
		SDL_Texture*& texture,
		SDL_Texture*& retiredTexture,
		const u8* rgba,
		u32 width,
		u32 height
	);

	// Destroys a texture retired by UploadRgbaToSdlTextureDeferringOld, if any, and sets it to nullptr.
	void ReleaseRetiredSdlTexture(SDL_Texture*& retiredTexture);

	// Makes `texture` an SDL_Texture of `renderer` that shows `gpuTexture` (RGBA8 colour target with sampler usage, width x
	// height, on the renderer's own SDL_GPUDevice): no copy. Keeps `texture` when it already wraps that GPU texture at that size,
	// else destroys it and wraps anew. False (and `texture` nullptr) when SDL refuses or an argument is missing.
	// The wrapper does not own the GPU texture: destroy the wrapper (SDL_DestroyTexture) before the GPU texture goes.
	bool WrapSdlGpuTexture
	(
		SDL_Renderer* renderer,
		SDL_Texture*& texture,
		SDL_GPUTexture* gpuTexture,
		u32 width,
		u32 height
	);

	// The SDL_GPUDevice of `renderer` when it is SDL's "gpu" renderer; nullptr for any other renderer (software, direct3d11,
	// opengl, ...) or none.
	SDL_GPUDevice* GetSdlRendererGpuDevice(SDL_Renderer* renderer);
} // namespace render
