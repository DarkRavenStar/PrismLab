// source/editor/ModelViewerPanel.h
// "Model Viewer" dock panel: the editor side of the renderer's PBR model viewer (glTF model, image based lighting, a material
// graph assigned to the model). The panel only holds the user's choices (ModelViewerRequest) and the picture the host got back;
// the host (main.cpp) hands the request to the renderer once the renderer's viewer API exists and stores the texture here, the
// same split as the Renderer Stress panel and StressGpu.h. Until then the panel lists the files and shows "no renderer yet".
//
// Asset folders are never committed: they come from the environment variables PRISMLAB_MODELS and PRISMLAB_ENVIRONMENTS
// (a folder each; models .gltf/.glb, environments Radiance .hdr), or from the folder fields in the panel.
#pragma once

#include <string>
#include <vector>

#include <core/BasicTypes.h>

namespace editor
{
constexpr u32 ASSET_PATH_CAPACITY = 260;

// What the renderer is asked to draw. Plain data, no ImGui, so the renderer side can take it as it is.
struct ModelViewerRequest
{
    char m_ModelPath[ASSET_PATH_CAPACITY] = {};  // empty = the built-in sphere
    char m_EnvironmentPath[ASSET_PATH_CAPACITY] = {};  // empty = the procedural sky
    bool m_UsesGraphMaterial = false;  // false = the model's own materials, true = the open material graph
    f32 m_Exposure = 1.0f;
    f32 m_EnvironmentRotation = 0.0f;  // degrees around the up axis
    bool m_IsOrbiting = true;
};

struct ModelViewerPanel
{
    ModelViewerRequest m_Request;
    char m_ModelFolder[ASSET_PATH_CAPACITY] = {};
    char m_EnvironmentFolder[ASSET_PATH_CAPACITY] = {};
    std::vector<std::string> m_ModelFileNames;  // file names found in m_ModelFolder
    std::vector<std::string> m_EnvironmentFileNames;
    i32 m_ModelIndex = -1;
    i32 m_EnvironmentIndex = -1;
    bool m_IsScanned = false;
    bool m_WantsPicture = false;  // the panel is visible: the host should render
    u64 m_Texture = 0;  // ImTextureID written by the host, 0 = none
    u32 m_TextureWidth = 0;
    u32 m_TextureHeight = 0;
    bool m_IsRendererAvailable = false;  // written by the host once the renderer's viewer exists
    std::string m_Status;  // last load problem or warning, written by the host
    bool m_HasGraphMaterial = false;  // written by the workspace: the open document has a compiled material
};

// Lists `folder` into `names`: files whose extension is one of `extensions` (lower case, with the dot), sorted by name.
void ScanAssetFolder(const char* folder, const std::vector<std::string>& extensions, std::vector<std::string>& names);

// Joins a folder and a file name with one forward slash into `out`; returns false when it does not fit.
bool JoinAssetPath(const char* folder, const char* name, char* path, u32 capacity);

void DrawModelViewerPanel(ModelViewerPanel& panel);
}  // namespace editor
