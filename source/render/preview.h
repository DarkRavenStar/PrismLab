// source/render/preview.h
// Material preview (stage R0): one shaded shape (sphere, plane, cube, torus, cylinder) rendered offscreen with the forward
// renderer. The editor's Viewport / Preview panel calls RenderPreview when the material changes and uploads the RGBA8 pixels
// into whatever texture its UI uses; nothing here needs a window.
#pragma once

#include <vector>

#include <core/types.h>

#include "material_pass.h"
#include "renderer.h"
#include "scene.h"

namespace render
{
struct MaterialPreview
{
    Renderer m_Renderer;
    MeshTable m_Meshes;
    MaterialTable m_Materials;
    InstanceTable m_Instances;
    MeshHandle m_Shapes[MESH_SHAPE_COUNT];
    MaterialHandle m_Material;
    MeshShape m_Shape = MeshShape::SPHERE;
    u32 m_Row = INVALID_ROW;
    f32 m_Yaw = 0.0f;
    ViewParams m_View;
    CullView m_Cull;
    FrameStats m_Stats;
    const MaterialProgram* m_Program = nullptr;  // compiled material graph; null = the fixed shader with m_Material
};

// The preview shows `shape` with `material`; the camera frames the shape (planes are seen at an angle).
bool CreateMaterialPreview(MaterialPreview& preview, Device& device, const ShaderBlobs& blobs, u32 size);
void DestroyMaterialPreview(MaterialPreview& preview);
void SetPreviewShape(MaterialPreview& preview, MeshShape shape);
void SetPreviewMaterial(MaterialPreview& preview, const MaterialRec& material);
void SetPreviewYaw(MaterialPreview& preview, f32 yaw);

// Draws the shape with a compiled material graph (material_pass.h) instead of the fixed shader; nullptr switches back. The
// program is not owned. While it compiles, the last good pipeline keeps drawing (or the fixed shader if there is none yet).
void SetPreviewProgram(MaterialPreview& preview, const MaterialProgram* program);

// Renders one frame; `rgba` receives size x size x 4 bytes, top row first.
bool RenderPreview(MaterialPreview& preview, std::vector<u8>& rgba);
}  // namespace render
