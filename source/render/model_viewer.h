// source/render/model_viewer.h
// PBR model viewer (stage R5): a ModelAsset (glTF or built in) drawn with metallic-roughness PBR and image based lighting
// (shaders/pbr.hlsl), an orbit camera and a switchable environment, offscreen like every other renderer entry point.
// One frame graph pass draws the environment as the background and then every instance of the model.
//
// Usage:
//   ModelViewer viewer;  CreateModelViewer(viewer, device, 512, 512, shaderDirectory);
//   ViewerSetModel(viewer, model);  ViewerSetEnvironment(viewer, ibl);
//   ViewerRender(viewer, { .m_Yaw = 0.5f }, &pixels);          // RGBA8, top row first
//   DestroyModelViewer(viewer);
// ViewerSetModel and ViewerSetEnvironment run their own short GPU frame (they upload); call them outside BeginFrame/EndFrame.
#pragma once

#include <string>
#include <vector>

#include <core/types.h>
#include <material/ir.h>
#include <material/shader_service.h>

#include "device.h"
#include "framegraph/framegraph.h"
#include "framegraph/framegraph_gpu.h"
#include "ibl.h"
#include "material_pass.h"
#include "model.h"
#include "renderer.h"  // DefaultShaderDirectory: the folder of the compiled shaders next to the executable

namespace render
{
constexpr u32 VIEWER_TEXTURE_SLOTS =
    7;  // base colour, metal-rough, normal, occlusion, emissive, specular cube, BRDF table

struct ViewerView
{
    f32 m_Yaw = 0.6f;  // radians around +Y
    f32 m_Pitch = 0.25f;  // radians above the horizon
    f32 m_Distance = 1.0f;  // multiple of the distance that fits the model
    f32 m_FieldOfView = 0.7f;  // vertical, radians
    f32 m_Exposure = 1.0f;
};

struct ViewerDraw
{
    u32 m_FirstIndex = 0;
    u32 m_IndexCount = 0;
    i32 m_VertexOffset = 0;
    u32 m_Material = 0;  // index into ModelViewer::m_Materials
    Affine m_World;
    f32 m_NormalRows[12] = {};  // inverse transpose of the linear part, 3 rows of 4
};

struct ViewerMaterial
{
    f32 m_BaseColor[4] = {};
    f32 m_MetalRoughNormalOcclusion[4] = {};
    f32 m_EmissiveCutoff[4] = {};  // rgb emissive, w alpha cutoff (negative = opaque)
    TextureHandle
        m_Textures[5];  // base colour, metal-rough, normal, occlusion, emissive (defaults when the model has none)
    bool m_DoubleSided = false;
};

struct ModelViewer
{
    Device* m_Device = nullptr;
    u32 m_Width = 0;
    u32 m_Height = 0;
    ShaderHandle m_ModelVertex;
    ShaderHandle m_ModelFragment;
    ShaderHandle m_BackgroundVertex;
    ShaderHandle m_BackgroundFragment;
    PipelineHandle m_ModelPipeline;
    PipelineHandle m_ModelPipelineBothSides;
    PipelineHandle m_BackgroundPipeline;
    TextureHandle m_Color;
    FrameGraph m_Graph;
    FgPool m_FgPool;
    FgGpuPool m_FgGpu;
    // Model.
    BufferHandle m_Vertices;
    BufferHandle m_Indices;
    std::vector<ViewerDraw> m_Draws;
    std::vector<ViewerMaterial> m_Materials;
    std::vector<TextureHandle> m_ModelTextures;  // everything ViewerSetModel created, destroyed with the model
    TextureHandle m_DefaultWhite;  // base colour, metal-rough, occlusion, emissive
    TextureHandle m_DefaultNormal;
    Sphere m_Bounds;
    // Environment.
    TextureHandle m_SpecularCube;
    TextureHandle m_BrdfTable;
    f32 m_Sh[SH_COEFFICIENTS][4] = {};
    u32 m_SpecularMips = 1;
    // Material graph (ViewerSetGraphMaterial): the generated surface lit by the same image based lighting.
    std::string m_ShaderDirectory;
    material::ShaderService* m_GraphService = nullptr;
    u64 m_GraphKey = 0;
    bool m_UseGraph = false;
    std::vector<f32> m_GraphParams;  // float4 per slot of the pipeline in use
    std::vector<f32> m_GraphPendingParams;  // of the newest submit
    ShaderHandle m_GraphPixel;
    PipelineHandle m_GraphPipeline;
    PipelineHandle m_GraphPipelineBothSides;
    u64 m_GraphBlobHash = 0;
    TextureHandle m_GraphTextures[MATERIAL_TEXTURE_SLOTS];  // the viewer owns them; empty slots read white
    ProgramState m_GraphState = ProgramState::EMPTY;
    std::string m_GraphError;
};

// Loads pbr.{VSModel,PSModel,VSBackground,PSBackground}.{spv,dxil} from `shaderDirectory`; false when missing.
bool CreateModelViewer(ModelViewer& viewer, Device& device, u32 width, u32 height, const char* shaderDirectory);
void DestroyModelViewer(ModelViewer& viewer);

// Uploads the model (vertices, indices, images with mips, materials). Replaces the previous model.
bool ViewerSetModel(ModelViewer& viewer, const ModelAsset& model);
// Uploads the lighting built by BuildIbl and the source for the background. Replaces the previous environment.
bool ViewerSetEnvironment(ModelViewer& viewer, const IblData& ibl);

// ---- material graph: replaces the model's own materials with a compiled graph (source/material), lit by the environment.
// `materialHlsl` is material::EmitHlsl text (swatch entry or not), `params` its parameter block. The compile runs on the
// service's threads; the previous pipeline (or the model's own materials) keeps drawing until the new one is ready. Needs the
// shader directory of CreateModelViewer to contain pbr_lighting.hlsli (compile_shaders.py copies it there).
void ViewerSetGraphMaterial
(
    ModelViewer& viewer,
    material::ShaderService& service,
    u64 key,
    const std::string& materialHlsl,
    const std::vector<material::Vec4>& params
);
// Binds an RGBA8 image to the graph texture slot 0..MATERIAL_TEXTURE_SLOTS-1 (prism_texture); runs its own short frame.
bool ViewerSetGraphTexture(ModelViewer& viewer, u32 slot, const u8* rgba, u32 width, u32 height);
// A value edit of the graph's parameter block: no recompile.
void ViewerSetGraphParam(ModelViewer& viewer, u32 slot, const material::Vec4& value);
// true = draw with the graph material (once its pipeline is ready), false = the model's own materials.
void ViewerUseGraphMaterial(ModelViewer& viewer, bool use);
// Creates the pipelines when a compile finished (ViewerRender calls it every frame; no blocking).
ProgramState ViewerPollGraphMaterial(ModelViewer& viewer);
// Blocks until the service is idle, then polls (tests, tools).
ProgramState ViewerWaitGraphMaterial(ModelViewer& viewer);

// Draws one frame; `pixels` (optional) receives the RGBA8 picture.
bool ViewerRender(ModelViewer& viewer, const ViewerView& view, std::vector<u8>* pixels);
}  // namespace render
