// source/editor/MsdfTextHost.cpp
// See MsdfTextHost.h. SDL contract used here: the draw texture (our atlas) is bound at fragment sampler 0, SDL's vertex shader outputs
// COLOR0 and TEXCOORD0, and a render state's fragment uniform buffer at slot 0 reaches the shader.
#include "MsdfTextHost.h"

#include <cstdio>
#include <cstring>
#include <vector>

#include <SDL3/SDL.h>
#include <core/Log.h>
#include <jobs/JobSystem.h>
#include <render/Renderer.h>

namespace editor
{
namespace
{
constexpr const char* GPU_RENDERER_NAME = "gpu";
constexpr const char* FRAGMENT_ENTRY = "PSMsdfTextSdl";
constexpr u32 UNIFORM_SLOT = 0;

bool ReadBlob(const char* directory, const char* extension, std::vector<u8>& out)
{
    char path[512];
    std::snprintf(path, sizeof path, "%s/MsdfText.%s.%s", directory, FRAGMENT_ENTRY, extension);
    size_t size = 0;
    void* data = SDL_LoadFile(path, &size);
    if (data == nullptr)
    {
        return false;
    }
    out.assign(static_cast<const u8*>(data), static_cast<const u8*>(data) + size);
    SDL_free(data);
    return true;
}

SDL_GPUShader* CreateFragmentShader(SDL_GPUDevice* device)
{
    char directory[512];
    render::DefaultShaderDirectory(directory, sizeof directory);
    const SDL_GPUShaderFormat formats = SDL_GetGPUShaderFormats(device);
    const bool useSpirv = (formats & SDL_GPU_SHADERFORMAT_SPIRV) != 0;
    const bool useDxil = !useSpirv && (formats & SDL_GPU_SHADERFORMAT_DXIL) != 0;
    if (!useSpirv && !useDxil)
    {
        return nullptr;
    }
    std::vector<u8> code;
    if (!ReadBlob(directory, useSpirv ? "spv" : "dxil", code))
    {
        CORE_LOG_WARNING
        (
            "MSDF text: shader blob not found in %s (build the prismlab_render_shaders target)",
            directory
        );
        return nullptr;
    }
    SDL_GPUShaderCreateInfo info = {};
    info.code = code.data();
    info.code_size = code.size();
    info.entrypoint = FRAGMENT_ENTRY;
    info.format = useSpirv ? SDL_GPU_SHADERFORMAT_SPIRV : SDL_GPU_SHADERFORMAT_DXIL;
    info.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    info.num_samplers = 1;
    info.num_uniform_buffers = 1;
    return SDL_CreateGPUShader(device, &info);
}

const MsdfHostFont* HostFont(const ImDrawCmd* command)
{
    return static_cast<const MsdfHostFont*>
    (
        static_cast<const ui::MsdfTextBackend*>(command->UserCallbackData)->m_HostData
    );
}

void BeginMsdf(const ImDrawList* /*drawList*/, const ImDrawCmd* command)
{
    const MsdfHostFont* font = HostFont(command);
    if (!SDL_SetGPURenderState(font->m_Renderer, font->m_State))
    {
        CORE_LOG_WARNING("MSDF text: SDL_SetGPURenderState failed: %s", SDL_GetError());
    }
}

void EndMsdf(const ImDrawList* /*drawList*/, const ImDrawCmd* command)
{
    const MsdfHostFont* font = HostFont(command);
    SDL_SetGPURenderState(font->m_Renderer, nullptr);
}
}  // namespace

bool InitMsdfTextHost(
    MsdfTextHost& host,
    SDL_Renderer* renderer,
    const MsdfFontBytes (&fonts)[MSDF_FONT_COUNT],
    const ui::TextStyle& style,
    jobs::JobSystem* jobs
)
{
    host = MsdfTextHost{};
    const char* name = SDL_GetRendererName(renderer);
    if (name == nullptr || std::strcmp(name, GPU_RENDERER_NAME) != 0)
    {
        return false;
    }
    host.m_Device = static_cast<SDL_GPUDevice*>
    (
        SDL_GetPointerProperty(SDL_GetRendererProperties(renderer), SDL_PROP_RENDERER_GPU_DEVICE_POINTER, nullptr)
    );
    host.m_Shader = host.m_Device != nullptr ? CreateFragmentShader(host.m_Device) : nullptr;
    if (host.m_Shader == nullptr)
    {
        ShutdownMsdfTextHost(host);
        return false;
    }
    for (u32 i = 0; i < MSDF_FONT_COUNT; ++i)
    {
        MsdfHostFont& font = host.m_Fonts[i];
        font.m_Renderer = renderer;
        if (fonts[i].m_Data == nullptr ||
            !ui::BuildMsdfAtlas(fonts[i].m_Data, fonts[i].m_Size, ui::FontSettings{}, jobs, font.m_Atlas, core::HeapAllocator()))
        {
            continue;  // this font stays on ImGui's bitmap glyphs
        }
        font.m_Texture = SDL_CreateTexture
        (
            renderer,
            SDL_PIXELFORMAT_RGBA32,
            SDL_TEXTUREACCESS_STATIC,
            static_cast<int>(font.m_Atlas.m_Width),
            static_cast<int>(font.m_Atlas.m_Height)
        );
        if (font.m_Texture == nullptr || !SDL_UpdateTexture
                                         (
                                             font.m_Texture,
                                             nullptr,
                                             font.m_Atlas.m_Pixels.data(),
                                             static_cast<int>(font.m_Atlas.m_Width * 4)
                                         ))
        {
            continue;
        }
        SDL_SetTextureScaleMode(font.m_Texture, SDL_SCALEMODE_LINEAR);
        SDL_SetTextureBlendMode(font.m_Texture, SDL_BLENDMODE_BLEND);
        SDL_GPURenderStateCreateInfo stateInfo = {};
        stateInfo.fragment_shader = host.m_Shader;
        font.m_State = SDL_CreateGPURenderState(renderer, &stateInfo);
        if (font.m_State == nullptr)
        {
            continue;
        }
        const ui::TextUniforms uniforms = ui::BuildTextUniforms(font.m_Atlas, style);
        SDL_SetGPURenderStateFragmentUniforms(font.m_State, UNIFORM_SLOT, &uniforms, sizeof uniforms);
        font.m_Backend.m_Atlas = &font.m_Atlas;
        font.m_Backend.m_AtlasTexture = reinterpret_cast<ImTextureID>(font.m_Texture);
        font.m_Backend.m_BeginCallback = BeginMsdf;
        font.m_Backend.m_EndCallback = EndMsdf;
        font.m_Backend.m_Style = style;
        font.m_Backend.m_HostData = &font;
        host.m_IsActive = true;
    }
    if (!host.m_IsActive)
    {
        ShutdownMsdfTextHost(host);
    }
    return host.m_IsActive;
}

void ShutdownMsdfTextHost(MsdfTextHost& host)
{
    for (MsdfHostFont& font : host.m_Fonts)
    {
        if (font.m_State != nullptr)
        {
            SDL_DestroyGPURenderState(font.m_State);
        }
        if (font.m_Texture != nullptr)
        {
            SDL_DestroyTexture(font.m_Texture);
        }
        font = MsdfHostFont{};
    }
    if (host.m_Shader != nullptr && host.m_Device != nullptr)
    {
        SDL_ReleaseGPUShader(host.m_Device, host.m_Shader);
    }
    host.m_Shader = nullptr;
    host.m_IsActive = false;
}

const ui::MsdfTextBackend* MsdfBackend(const MsdfTextHost& host, u32 index)
{
    if (!host.m_IsActive || index >= MSDF_FONT_COUNT || host.m_Fonts[index].m_Backend.m_BeginCallback == nullptr)
    {
        return nullptr;
    }
    return &host.m_Fonts[index].m_Backend;
}
}  // namespace editor
