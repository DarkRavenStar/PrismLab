// source/render/EditorPreview.cpp
// The editor's material preview: device + compiled program + SDL_Texture, updated from the document's published result.
#include "EditorPreview.h"

#include "SDL3/SDL.h"

#include "core/Log.h"
#include "material/ShaderService.h"
#include "ui/SdlTextureUpload.h"

namespace render
{
namespace
{
constexpr u64 PREVIEW_MATERIAL_KEY = 1;  // the editor has one preview material; new versions supersede each other

bool CreateEditorPreview(EditorPreview& preview)
{
    preview.m_HasTriedCreate = true;
    if (material::FindDxc().empty())
    {
        CORE_LOG_INFO("render: no DXC found, the material preview keeps the placeholder");
        return false;
    }
    if (!CreateDevice(preview.m_Device, {}))
    {
        return false;
    }
    char shaderDirectory[512];
    DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
    if (!LoadShaderBlobs(shaderDirectory, preview.m_Blobs) ||
        !CreateMaterialPreview(preview.m_Preview, preview.m_Device, preview.m_Blobs, EDITOR_PREVIEW_SIZE, preview.m_Context))
    {
        DestroyDevice(preview.m_Device);
        return false;
    }
    preview.m_Service = material::ShaderServiceCreate({ .m_DxilFolder = material::FindDxilFolder() }, preview.m_Context.m_Jobs);
    SetPreviewProgram(preview.m_Preview, &preview.m_Program);
    preview.m_IsReady = true;
    return true;
}
}  // namespace

SDL_Texture* UpdateEditorPreview(EditorPreview& preview, SDL_Renderer* renderer, const EditorPreviewInput& input)
{
    if (!preview.m_HasTriedCreate)
    {
        CreateEditorPreview(preview);
    }
    if (!preview.m_IsReady || input.m_Hlsl == nullptr || input.m_Parameters == nullptr || input.m_Hlsl->empty())
    {
        return preview.m_Texture;  // whatever was last good (nullptr at first)
    }
    SyncMaterial
    (
        preview.m_Program,
        preview.m_Feed,
        preview.m_Device,
        *preview.m_Service,
        PREVIEW_MATERIAL_KEY,
        input.m_Version,
        *input.m_Hlsl,
        *input.m_Parameters
    );
    if (core::IsNullHandle(preview.m_Program.m_LitPipeline))
    {
        return preview.m_Texture;  // first compile still running: nothing to draw with yet
    }
    if (input.m_Shape != preview.m_Preview.m_Shape)
    {
        SetPreviewShape(preview.m_Preview, input.m_Shape);
    }
    // The pipeline stamp changes when a compile finished (the new pipelines read the new parameter layout).
    const u32 stamp = preview.m_Program.m_LitPipeline.m_Index * 4096u + preview.m_Program.m_LitPipeline.m_Generation;
    const bool changed = preview.m_RenderedVersion != input.m_Version || stamp != preview.m_RenderedPipelineStamp ||
                         preview.m_RenderedParameters != preview.m_Program.m_Parameters ||
                         preview.m_RenderedYaw != input.m_Yaw || preview.m_RenderedShape != input.m_Shape ||
                         preview.m_Texture == nullptr;
    if (!changed)
    {
        return preview.m_Texture;
    }
    SetPreviewYaw(preview.m_Preview, input.m_Yaw);
    if (RenderPreview(preview.m_Preview, preview.m_Pixels) && UploadRgbaToSdlTexture
                                                              (
                                                                  renderer,
                                                                  preview.m_Texture,
                                                                  preview.m_Pixels.data(),
                                                                  EDITOR_PREVIEW_SIZE,
                                                                  EDITOR_PREVIEW_SIZE
                                                              ))
    {
        preview.m_RenderedParameters = preview.m_Program.m_Parameters;
        preview.m_RenderedVersion = input.m_Version;
        preview.m_RenderedYaw = input.m_Yaw;
        preview.m_RenderedShape = input.m_Shape;
        preview.m_RenderedPipelineStamp = stamp;
        ++preview.m_RenderCount;
    }
    return preview.m_Texture;
}

void DestroyEditorPreview(EditorPreview& preview)
{
    if (preview.m_Texture != nullptr)
    {
        SDL_DestroyTexture(preview.m_Texture);
    }
    if (preview.m_IsReady)
    {
        DestroyMaterial(preview.m_Program);
        DestroyMaterialPreview(preview.m_Preview);
        if (preview.m_Service != nullptr)
        {
            material::ShaderServiceDestroy(preview.m_Service);
        }
        DestroyDevice(preview.m_Device);
    }
    preview = EditorPreview{};
}
}  // namespace render
