// source/editor/model_viewer_gpu.cpp
// Device + viewer created on first use; the model and environment are re-uploaded only when the request's choice changes.
#include <SDL3/SDL.h>
#include <core/log.h>
#include <editor/model_viewer_gpu.h>
#include <render/gltf_import.h>
#include <render/ibl.h>
#include <render/image_decode.h>
#include <render/ui/sdl_texture.h>

namespace
{
using namespace editor;

constexpr u32 MATERIAL_GRID_COLUMNS = 5;
constexpr u32 MATERIAL_GRID_ROWS = 5;
constexpr f32 ORBIT_RADIANS_PER_SECOND = 0.5f;
constexpr f32 DEGREES_TO_RADIANS = 3.14159265f / 180.0f;

bool CreateGpu(ModelViewerGpu& gpu)
{
    gpu.m_Tried = true;
    if (!render::CreateDevice(gpu.m_Device, {}))
    {
        CORE_LOG_INFO("model viewer: no GPU device");
        return false;
    }
    char shaderDirectory[512];
    render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
    if (!render::CreateModelViewer
        (
            gpu.m_Viewer,
            gpu.m_Device,
            MODEL_VIEWER_PICTURE_SIZE,
            MODEL_VIEWER_PICTURE_SIZE,
            shaderDirectory
        ))
    {
        CORE_LOG_INFO("model viewer: shaders not found in %s", shaderDirectory);
        render::DestroyDevice(gpu.m_Device);
        return false;
    }
    gpu.m_Service = material::ShaderServiceCreate({});
    gpu.m_Ready = true;
    return true;
}

// Loads the glTF the request names, or the material grid when the path is empty; false (with panel.m_Status set) on failure.
bool LoadModel(ModelViewerGpu& gpu, ModelViewerPanel& panel)
{
    render::ModelAsset model;
    const char* path = panel.m_Request.m_ModelPath;
    if (path[0] == '\0')
    {
        model = render::MakeMaterialGridModel(MATERIAL_GRID_COLUMNS, MATERIAL_GRID_ROWS);
    }
    else
    {
        render::GltfReport report;
        if (!render::ImportGltfFile(path, model, report))
        {
            panel.m_Status = "model: " + report.m_Error;
            return false;
        }
        panel.m_Status = report.m_Warnings.empty() ? std::string() : report.m_Warnings.front();
    }
    return render::ViewerSetModel(gpu.m_Viewer, model);
}

// The environment the request names: a Radiance .hdr file, or the procedural sky when the path is empty. false (with
// panel.m_Status set) when the file cannot be read; the previous environment then stays.
bool LoadEnvironment(ModelViewerGpu& gpu, ModelViewerPanel& panel)
{
    constexpr u32 SKY_CUBE_SIZE = 256;
    constexpr u32 HDR_CUBE_SIZE = 128;
    render::EnvironmentCube cube;
    const char* path = panel.m_Request.m_EnvironmentPath;
    if (path[0] == '\0')
    {
        render::RenderSkyToCube(render::SkyDesc{}, SKY_CUBE_SIZE, cube);
    }
    else
    {
        size_t byteCount = 0;
        void* bytes = SDL_LoadFile(path, &byteCount);
        std::vector<f32> rgb;
        u32 width = 0;
        u32 height = 0;
        const bool decoded =
            bytes != nullptr && render::DecodeHdrImage(static_cast<const u8*>(bytes), byteCount, width, height, rgb);
        SDL_free(bytes);
        if (!decoded)
        {
            panel.m_Status = std::string("environment: cannot read ") + path + " (Radiance .hdr only)";
            return false;
        }
        render::EquirectangularToCube(rgb.data(), width, height, 0.0f, HDR_CUBE_SIZE, cube);
    }
    render::IblData ibl;
    render::BuildIbl(cube, render::IblDesc{}, ibl);
    return render::ViewerSetEnvironment(gpu.m_Viewer, ibl);
}

// Hands the open document's compiled material to the viewer: a recompile for new HLSL, a plain value update for edits.
void UpdateGraphMaterial(ModelViewerGpu& gpu, ModelViewerPanel& panel, const MaterialResult* material)
{
    const bool use = panel.m_Request.m_UseGraphMaterial && material != nullptr && material->m_Version != 0;
    if (use && material->m_Version != gpu.m_GraphVersion)
    {
        std::vector<material::Vec4> params(material->m_Params.size() / 4);
        for (size_t slot = 0; slot < params.size(); ++slot)
        {
            const f32* value = &material->m_Params[slot * 4];
            params[slot] = { value[0], value[1], value[2], value[3] };
        }
        render::ViewerSetGraphMaterial(gpu.m_Viewer, *gpu.m_Service, material->m_Version, material->m_Hlsl, params);
        gpu.m_GraphVersion = material->m_Version;
        gpu.m_GraphParams = material->m_Params;
    }
    else if (use && material->m_Params != gpu.m_GraphParams)
    {
        for (u32 slot = 0; slot < material->m_Params.size() / 4; ++slot)
        {
            const f32* value = &material->m_Params[slot * 4];
            render::ViewerSetGraphParam(gpu.m_Viewer, slot, { value[0], value[1], value[2], value[3] });
        }
        gpu.m_GraphParams = material->m_Params;
    }
    render::ViewerUseGraphMaterial(gpu.m_Viewer, use);
    if (use && gpu.m_Viewer.m_GraphState == render::ProgramState::FAILED)
    {
        panel.m_Status = "material graph: " + gpu.m_Viewer.m_GraphError;
    }
}
}  // namespace

namespace editor
{
SDL_Texture* UpdateModelViewerGpu(
    ModelViewerGpu& gpu,
    SDL_Renderer* renderer,
    ModelViewerPanel& panel,
    const MaterialResult* material
)
{
    if (!gpu.m_Tried)
    {
        CreateGpu(gpu);
    }
    if (!gpu.m_Ready)
    {
        return gpu.m_Texture;
    }
    const ModelViewerRequest& request = panel.m_Request;
    if (!gpu.m_Loaded || gpu.m_LoadedModel != request.m_ModelPath)
    {
        gpu.m_LoadedModel = request.m_ModelPath;  // set before loading: a bad file is not retried every frame
        LoadModel(gpu, panel);
    }
    if (!gpu.m_Loaded || gpu.m_LoadedEnvironment != request.m_EnvironmentPath)
    {
        gpu.m_LoadedEnvironment = request.m_EnvironmentPath;
        LoadEnvironment(gpu, panel);
    }
    gpu.m_Loaded = true;
    UpdateGraphMaterial(gpu, panel, material);
    const u64 now = SDL_GetTicks();
    const f32 seconds = gpu.m_LastTicks == 0 ? 0.0f : static_cast<f32>(now - gpu.m_LastTicks) * 0.001f;
    gpu.m_LastTicks = now;
    if (request.m_Orbit)
    {
        gpu.m_Yaw += seconds * ORBIT_RADIANS_PER_SECOND;
    }
    render::ViewerView view;
    view.m_Yaw = gpu.m_Yaw + request.m_EnvironmentRotation * DEGREES_TO_RADIANS;
    view.m_Exposure = request.m_Exposure;
    if (render::ViewerRender(gpu.m_Viewer, view, &gpu.m_Pixels))
    {
        render::UploadRgbaToSdlTexture
        (
            renderer,
            gpu.m_Texture,
            gpu.m_Pixels.data(),
            MODEL_VIEWER_PICTURE_SIZE,
            MODEL_VIEWER_PICTURE_SIZE
        );
    }
    return gpu.m_Texture;
}

void DestroyModelViewerGpu(ModelViewerGpu& gpu)
{
    if (gpu.m_Texture != nullptr)
    {
        SDL_DestroyTexture(gpu.m_Texture);
    }
    if (gpu.m_Ready)
    {
        render::DestroyModelViewer(gpu.m_Viewer);
        material::ShaderServiceDestroy(gpu.m_Service);
        render::DestroyDevice(gpu.m_Device);
    }
    gpu = ModelViewerGpu{};
}
}  // namespace editor
