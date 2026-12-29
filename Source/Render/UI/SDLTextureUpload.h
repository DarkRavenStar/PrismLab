// Source/Render/UI/SDLTextureUpload.h
// Bridge from a rendered preview to the editor.
//
// How it works:
//   - Copies RGBA8 pixels (RenderPreview, readback) into an SDL_Texture.
//   - That texture belongs to the SDL_Renderer that the ImGui backend draws with.
//   - The editor stores the texture pointer in ViewportSlot::m_Texture.
//
// Zero readback:
//   - It applies when the SDL_Renderer is SDL's "gpu" renderer and the render::Device adopted its SDL_GPUDevice.
//   - The adopted device is DeviceDesc::m_ExternalSDLGPUDevice.
//   - Then WrapSDLGPUTexture hands the device's colour target itself to the renderer instead.
//   - There is no download, no staging copy, no SDL_UpdateTexture.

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
	bool UploadRGBAToSDLTexture(SDL_Renderer* renderer, SDL_Texture*& texture, const u8* rgba, u32 width, u32 height);

	// UploadRGBAToSDLTexture for a texture ImGui may still draw this frame. The editor records ImGui::Image with the texture of
	// the last frame (DrawWorkspace) before the panels update and renders the draw data after, so a texture replaced for a new
	// size must outlive that render: it moves to `retiredTexture` instead of being destroyed. Call ReleaseRetiredSDLTexture
	// once the frame that recorded it has been rendered (at the next update). An unreleased retired texture is destroyed here.
	bool UploadRGBAToSDLTextureDeferringOld
	(
		SDL_Renderer* renderer,
		SDL_Texture*& texture,
		SDL_Texture*& retiredTexture,
		const u8* rgba,
		u32 width,
		u32 height
	);

	// Destroys a texture retired by UploadRGBAToSDLTextureDeferringOld, if any, and sets it to nullptr.
	void ReleaseRetiredSDLTexture(SDL_Texture*& retiredTexture);

	// The one-frame deferred retire: moves `texture` to `retiredTexture` (destroying an older retired one first) and sets
	// `texture` to nullptr, so ImGui draw data recorded this frame can still present it. No-op when `texture` is null.
	void RetireSDLTexture(SDL_Texture*& texture, SDL_Texture*& retiredTexture);

	// Makes `texture` an SDL_Texture of `renderer` that shows `gpuTexture` (RGBA8 colour target with sampler usage, width x
	// height, on the renderer's own SDL_GPUDevice): no copy. Keeps `texture` when it already wraps that GPU texture at that size,
	// else destroys it and wraps anew. Invalid arguments leave `texture` unchanged; SDL creation failure leaves it null.
	// The wrapper does not own the GPU texture: destroy the wrapper (SDL_DestroyTexture) before the GPU texture goes.
	bool WrapSDLGPUTexture(SDL_Renderer* renderer, SDL_Texture*& texture, SDL_GPUTexture* gpuTexture, u32 width, u32 height);

	// WrapSDLGPUTexture for a wrapper ImGui may still draw this frame: a replaced wrapper moves to `retiredTexture`
	// (RetireSDLTexture) instead of being destroyed; call ReleaseRetiredSDLTexture at the next update.
	bool WrapSDLGPUTextureDeferringOld
	(
		SDL_Renderer* renderer,
		SDL_Texture*& texture,
		SDL_Texture*& retiredTexture,
		SDL_GPUTexture* gpuTexture,
		u32 width,
		u32 height
	);

	// The SDL_GPUDevice of `renderer` when it is SDL's "gpu" renderer; nullptr for any other renderer (software, direct3d11,
	// opengl, ...) or none.
	SDL_GPUDevice* GetSDLRendererGPUDevice(SDL_Renderer* renderer);
} // namespace render
