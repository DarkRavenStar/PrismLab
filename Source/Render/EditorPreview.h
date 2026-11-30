// Source/Render/EditorPreview.h
// Everything the editor's Viewport panel needs from the renderer, in one object: a GPU device of its own, the fixed shaders,
// a shader service, the material preview and its compiled program, and the SDL_Texture the ImGui SDL_Renderer backend draws.
// The editor publishes its material document (version, HLSL, parameter block) once per frame; the preview recompiles when the
// version changes, rewrites only the parameter block when only values changed, renders when something changed, and returns
// the texture. Without a GPU (headless runs, no driver, no DXC) it returns nullptr and the panel keeps its placeholder.
//
// EDITOR USE (a few lines in main.cpp, after DrawWorkspace of the previous frame):
//   static render::EditorPreview preview;                               // Create on first use, Destroy at exit
//   const editor::MaterialResult* m = workspace.m_Document->Material();
//   if (m != nullptr && m->m_Version != 0)
//   {
//       SDL_Texture* t = render::UpdateEditorPreview(preview, renderer, { .m_Version = m->m_Version, .m_Hlsl = &m->m_Hlsl,
//                                                                         .m_Parameters = &m->m_Parameters,
//                                                                         .m_ParameterPlaces = &m->m_ParameterPlaces });
//       slot.m_TextureId = reinterpret_cast<u64>(t); slot.m_Width = slot.m_Height = render::EDITOR_PREVIEW_SIZE;
//   }
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "MaterialPreview.h"
#include "MaterialProgram.h"
#include "Renderer.h"

#include "Core/BasicTypes.h"

struct SDL_Renderer;
struct SDL_Texture;

namespace render
{
	constexpr u32 EDITOR_PREVIEW_SIZE = 256;

	struct EditorPreviewInput
	{
		u64 m_Version = 0; // editor::MaterialResult::m_Version
		const std::string* m_Hlsl = nullptr; // MaterialResult::m_Hlsl (EmitHlsl text, swatch entry included)
		const std::vector<f32>* m_Parameters = nullptr; // MaterialResult::m_Parameters, 4 floats per slot
		const std::vector<material::ParameterPlace>* m_ParameterPlaces = nullptr; // MaterialResult::m_ParameterPlaces
		MeshShape m_Shape = MeshShape::SPHERE;
		f32 m_Yaw = 0.0f; // radians, e.g. driven by the panel's mouse drag
	};

	struct EditorPreview
	{
		bool m_HasTriedCreate = false; // creation was attempted (a failure is not retried every frame)
		bool m_IsReady = false;
		RenderContext m_Context; // set by the application before the first UpdateEditorPreview
		Device m_Device;
		ShaderBlobs m_Blobs;
		material::ShaderService* m_Service = nullptr;
		MaterialPreview m_Preview;
		MaterialProgram m_Program;
		MaterialFeed m_Feed;
		SDL_Texture* m_Texture = nullptr;
		std::vector<u8> m_Pixels;
		// What the last rendered picture was made from.
		std::vector<f32> m_RenderedParameters;
		u64 m_RenderedVersion = 0;
		f32 m_RenderedYaw = -1.0f;
		MeshShape m_RenderedShape = MeshShape::SPHERE;
		u32 m_RenderedPipelineStamp = 0;
		u32 m_RenderCount = 0; // pictures rendered so far (tests, statistics)
	};

	// Returns the texture to show (nullptr when there is no GPU, no result yet, or nothing compiled yet). Safe to call every frame.
	SDL_Texture* UpdateEditorPreview(EditorPreview& preview, SDL_Renderer* renderer, const EditorPreviewInput& input);
	void DestroyEditorPreview(EditorPreview& preview);
} // namespace render
