// Source/Render/EditorPreview.h
// Everything the editor's Viewport panel needs from the renderer, in one object: the material preview and its compiled
// program, and the SDL_Texture the ImGui SDL_Renderer backend draws.
//
// GPU device and shader service:
//   - It draws on a GPU device and compiles through a shader service that the caller shares with it.
//   - The caller does so with CreateEditorPreview: the editor, Source/Editor/EditorGPU.h.
//   - When nobody gave it any, it uses ones of its own that the first update creates.
//
// How it works:
//   - The editor publishes its material document (version, HLSL, parameter block) once per frame.
//   - The preview recompiles when the version changes.
//   - It rewrites only the parameter block when only values changed.
//   - It renders when something changed, and returns the texture.
//
// Without a GPU:
//   - Headless runs, no driver or no DXC: it returns nullptr and the panel keeps its placeholder.
//
// Shared device:
//   - The SDL_Renderer may be SDL's "gpu" renderer on the preview's own SDL_GPUDevice (the editor's device adopted it).
//   - Then nothing is read back: m_Texture wraps the preview's colour target (WrapSDLGPUTexture, UI/SDLTextureUpload.h).
//
// USE with a device and service of its own (after DrawWorkspace of the previous frame):
//   static render::EditorPreview preview;                               // Create on first use, Destroy at exit
//   preview.m_Context = { .m_Jobs = &jobSystem };
//   const editor::MaterialResult* m = workspace.m_Document->Material();
//   if (m != nullptr && m->m_Version != 0)
//   {
//       SDL_Texture* t = render::UpdateEditorPreview(preview, renderer, { .m_Version = m->m_Version, .m_Hlsl = &m->m_Hlsl,
//                                                                         .m_Parameters = &m->m_Parameters,
//                                                                         .m_ParameterPlaces = &m->m_ParameterPlaces });
//       slot.m_TextureId = reinterpret_cast<u64>(t); slot.m_Width = preview.m_Width; slot.m_Height = preview.m_Height;
//   }

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "MaterialPreview.h"
#include "MaterialProgram.h"
#include "PanelRenderSize.h"
#include "Renderer.h"

#include "Core/BasicTypes.h"

struct SDL_Renderer;
struct SDL_Texture;

namespace render
{
	// each side of the picture while the panel's size is unknown
	inline constexpr u32 EDITOR_PREVIEW_SIZE = 256;

	struct EditorPreviewInput
	{
		u64 m_Version = 0; // editor::MaterialResult::m_Version
		// MaterialResult::m_Hlsl (EmitHLSL text, swatch entry included)
		const std::string* m_Hlsl = nullptr;
		AlphaMode m_AlphaMode = AlphaMode::OPAQUE_SURFACE; // MaterialResult::m_AlphaMode
		// MaterialResult::m_Parameters, 4 floats per slot
		const std::vector<f32>* m_Parameters = nullptr;
		// MaterialResult::m_ParameterPlaces
		const std::vector<material::ParameterPlace>* m_ParameterPlaces = nullptr;
		MeshShape m_Shape = MeshShape::SPHERE;
		f32 m_Yaw = 0.0f; // radians, e.g. driven by the panel's mouse drag
		// tilt, zoom and pan from the shape's resting view (CameraControls.h)
		PreviewCamera m_Camera = {};
		u32 m_TargetWidth = 0; // the panel's size in pixels; 0 = unknown (PanelRenderSize.h)
		u32 m_TargetHeight = 0;
	};

	struct EditorPreview
	{
		// creation was attempted (a failure is not retried every frame)
		bool m_HasTriedCreate = false;
		bool m_IsReady = false;
		// Given to CreateEditorPreview, or set by the application before the first UpdateEditorPreview of a preview that
		// creates its own device.
		RenderContext m_Context;
		// What the preview draws and compiles with: the caller's (CreateEditorPreview), or its own (m_OwnsGpu).
		Device* m_Device = nullptr;
		material::ShaderService* m_Service = nullptr;
		// m_Device is m_OwnDevice and m_Service is the preview's too: DestroyEditorPreview ends both
		bool m_OwnsGpu = false;
		Device m_OwnDevice;
		ShaderBlobs m_OwnBlobs;
		MaterialPreview m_Preview;
		MaterialProgram m_Program;
		MaterialFeed m_Feed;
		SDL_Texture* m_Texture = nullptr;
		// a replaced m_Texture the last frame's ImGui draw data may still show: destroyed at the next update
		SDL_Texture* m_RetiredTexture = nullptr;
		std::vector<u8> m_Pixels; // the readback path's picture (empty under zero readback)
		// m_Texture wraps the preview's colour target instead of holding a copy: it must go before that target is replaced
		// (resize) or destroyed.
		bool m_UsesZeroReadback = false;
		PanelRenderSizeTracker m_SizeTracker;
		RefusedRenderSize m_RefusedSize;
		u32 m_Width = EDITOR_PREVIEW_SIZE; // the size of the picture in m_Texture and m_Pixels
		u32 m_Height = EDITOR_PREVIEW_SIZE;
		// What the last rendered picture was made from.
		std::vector<f32> m_RenderedParameters;
		u64 m_RenderedVersion = 0;
		f32 m_RenderedYaw = -1.0f;
		PreviewCamera m_RenderedCamera;
		MeshShape m_RenderedShape = MeshShape::SPHERE;
		GraphicsPipelineHandle m_RenderedLitPipeline; // a new handle means a compile finished
		u32 m_RenderCount = 0; // pictures rendered so far (tests, statistics)
	};

	// The first step of creating a preview, before it needs a GPU: marks the one attempt (m_HasTriedCreate) and looks for DXC.
	// False (logged) without DXC: the preview keeps its placeholder, so create no device for it.
	bool BeginEditorPreviewCreate(EditorPreview& preview);

	// Creates the preview on the caller's device, with the fixed shaders loaded for it and the caller's shader service. All
	// three, and the job system of `context`, must outlive the preview. False when the preview cannot be made.
	bool CreateEditorPreview
	(
		EditorPreview& preview,
		Device& device,
		const ShaderBlobs& blobs,
		material::ShaderService& service,
		const RenderContext& context
	);

	// Returns the texture to show (nullptr when there is no GPU, no result yet, or nothing compiled yet). Safe to call every frame.
	// A preview whose creation nobody has begun is created here, on a device and shader service of its own.
	SDL_Texture* UpdateEditorPreview(EditorPreview& preview, SDL_Renderer* renderer, const EditorPreviewInput& input);

	// The window renderer lost what its textures held: the next update renders and uploads again, into a new texture. Call it
	// between two frames.
	void InvalidateEditorPreviewPicture(EditorPreview& preview);

	void DestroyEditorPreview(EditorPreview& preview);
} // namespace render
