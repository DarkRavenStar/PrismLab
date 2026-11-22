// source/editor/ModelViewerGpu.h
// The picture of the Model Viewer panel: a GPU device and render::ModelViewer of their own draw the model the panel asks for
// (a glTF file, or the material-grid test model) lit by an image based environment (the procedural sky for now) and copy the
// RGBA image to an SDL_Texture that ImGui draws.
//
// Without a GPU or compiled shaders UpdateModelViewerGpu returns nullptr and the panel keeps its "no viewer" text.
//
// USAGE (main.cpp, once per frame, after DrawWorkspace): `if (workspace.m_ModelViewerPanel.m_WantsPicture)` call
// UpdateModelViewerGpu with the panel and the SDL_Renderer and store the texture in the panel; DestroyModelViewerGpu at exit.
#pragma once

#include <string>
#include <vector>

#include "core/BasicTypes.h"
#include "editor/Document.h"
#include "editor/ModelViewerPanel.h"
#include "editor/OutlinerPanel.h"
#include "material/ShaderService.h"
#include "render/Device.h"
#include "render/ModelViewer.h"
#include "render/RenderSystems.h"
#include "scene/ModelScene.h"

struct SDL_Renderer;
struct SDL_Texture;

namespace editor
{
constexpr u32 MODEL_VIEWER_PICTURE_SIZE = 512;

struct ModelViewerGpu
{
    bool m_HasTriedCreate = false;  // creation was attempted (a failure is not retried every frame)
    bool m_IsReady = false;
    bool m_IsLoaded = false;  // the first model and environment were uploaded
    render::RenderContext m_Context;  // set by the application before the first UpdateModelViewerGpu (compiles use its job system)
    render::Device m_Device;
    render::ModelViewer m_Viewer;
    material::ShaderService* m_ShaderService = nullptr;  // compiles the graph's HLSL on the job system's blocking lane
    u64 m_GraphVersion = 0;  // MaterialResult::m_Version last submitted to the viewer
    std::vector<f32> m_GraphParameters;  // MaterialResult::m_Params last sent, to find value edits
    SDL_Texture* m_Texture = nullptr;
    std::vector<u8> m_Pixels;
    std::vector<render::LightHandle> m_PanelLights;  // the lights made from the panel's list, replaced every frame
    std::string m_LoadedModelPath;  // the request's path the viewer currently holds ("" = the material grid)
    std::string m_LoadedEnvironmentPath;
    std::vector<core::Affine> m_SceneWorlds;  // scratch: the scene's world matrix per model instance
    std::vector<u8> m_SceneShown;
    f32 m_Yaw = 0.6f;
    u64 m_LastTicks = 0;
};

// Renders one picture for `panel`'s request and returns the texture (nullptr without a GPU). Load errors go to panel.m_Status.
// `material` is the open document's compiled material (nullptr when it has none); it is used when the request asks for it.
// `outliner` (optional) is filled from the loaded model and sends its world matrices and visibility to the viewer.
SDL_Texture* UpdateModelViewerGpu
(
    ModelViewerGpu& gpu,
    SDL_Renderer* renderer,
    ModelViewerPanel& panel,
    const MaterialResult* material,
    OutlinerPanel* outliner = nullptr
);
void DestroyModelViewerGpu(ModelViewerGpu& gpu);
}  // namespace editor
