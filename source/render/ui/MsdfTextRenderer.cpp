// source/render/ui/MsdfTextRenderer.cpp
// SDL GPU side of the MSDF text: see MsdfTextRenderer.h and shaders/MsdfText.hlsl.
#include <cstdio>

#include <SDL3/SDL.h>
#include <core/Log.h>
#include <render/ui/MsdfTextRenderer.h>

namespace render
{
namespace
{
constexpr u32 VERTEX_UNIFORM_SLOT = 0;
constexpr u32 FRAGMENT_UNIFORM_SLOT = 0;
constexpr u32 VERTEX_LOCATION_POSITION = 0;
constexpr u32 VERTEX_LOCATION_UV = 1;
constexpr u32 VERTEX_LOCATION_COLOR = 2;

bool ReadBlob(const char* directory, const char* entry, const char* extension, std::vector<u8>& out)
{
    char path[512];
    std::snprintf(path, sizeof path, "%s/MsdfText.%s.%s", directory, entry, extension);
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

ShaderHandle LoadShader(
    Device& device,
    const char* directory,
    const char* entry,
    ShaderStage stage,
    u32 uniforms,
    u32 samplers
)
{
    std::vector<u8> spirv;
    std::vector<u8> dxil;
    if (!ReadBlob(directory, entry, "spv", spirv) || !ReadBlob(directory, entry, "dxil", dxil))
    {
        return {};
    }
    return CreateShader
    (
        device,
        { .m_DebugName = entry,
          .m_Stage = stage,
          .m_EntryPoint = entry,
          .m_Spirv = spirv.data(),
          .m_SpirvSize = static_cast<u32>(spirv.size()),
          .m_Dxil = dxil.data(),
          .m_DxilSize = static_cast<u32>(dxil.size()),
          .m_UniformBufferCount = uniforms,
          .m_SamplerCount = samplers }
    );
}

bool EnsureCapacity(MsdfTextRenderer& renderer, u32 glyphCount)
{
    if (glyphCount <= renderer.m_GlyphCapacity && !core::IsInvalidHandle(renderer.m_Vertices))
    {
        return true;
    }
    Device& device = *renderer.m_Device;
    u32 capacity = renderer.m_GlyphCapacity > 0 ? renderer.m_GlyphCapacity : INITIAL_GLYPH_CAPACITY;
    while (capacity < glyphCount)
    {
        capacity *= 2;
    }
    DestroyBuffer(device, renderer.m_Vertices);
    DestroyBuffer(device, renderer.m_Indices);
    renderer.m_Vertices = CreateBuffer
    (
        device,
        { .m_DebugName = "MsdfTextVertices",
          .m_Size = capacity * ui::VERTICES_PER_GLYPH * TEXT_VERTEX_STRIDE,
          .m_Usage = BUFFER_USAGE_VERTEX }
    );
    renderer.m_Indices = CreateBuffer
    (
        device,
        { .m_DebugName = "MsdfTextIndices",
          .m_Size = capacity * ui::INDICES_PER_GLYPH * static_cast<u32>(sizeof(u32)),
          .m_Usage = BUFFER_USAGE_INDEX }
    );
    renderer.m_GlyphCapacity = capacity;
    return !core::IsInvalidHandle(renderer.m_Vertices) && !core::IsInvalidHandle(renderer.m_Indices);
}
}  // namespace

bool CreateMsdfTextRenderer(
    Device& device,
    const char* shaderDirectory,
    const ui::MsdfAtlas& atlas,
    TextureFormat targetFormat,
    MsdfTextRenderer& renderer
)
{
    renderer = MsdfTextRenderer{};
    renderer.m_Device = &device;
    renderer.m_Atlas = &atlas;
    renderer.m_VertexShader = LoadShader(device, shaderDirectory, "VSMsdfText", ShaderStage::VERTEX, 1, 0);
    renderer.m_FragmentShader = LoadShader(device, shaderDirectory, "PSMsdfText", ShaderStage::FRAGMENT, 1, 1);
    if (core::IsInvalidHandle(renderer.m_VertexShader) || core::IsInvalidHandle(renderer.m_FragmentShader))
    {
        CORE_LOG_ERROR("render: MSDF text shaders not found in '%s'", shaderDirectory);
        DestroyMsdfTextRenderer(renderer);
        return false;
    }
    GraphicsPipelineDesc pipeline;
    pipeline.m_DebugName = "MsdfText";
    pipeline.m_VertexShader = renderer.m_VertexShader;
    pipeline.m_FragmentShader = renderer.m_FragmentShader;
    pipeline.m_SlotCount = 1;
    pipeline.m_Slots[0] = { .m_Stride = TEXT_VERTEX_STRIDE, .m_IsPerInstance = false };
    pipeline.m_AttributeCount = 3;
    pipeline.m_Attributes[0] = { .m_Location = VERTEX_LOCATION_POSITION,
                                 .m_Slot = 0,
                                 .m_Format = VertexFormat::FLOAT2,
                                 .m_Offset = offsetof(ui::TextVertex, m_X) };
    pipeline.m_Attributes[1] = { .m_Location = VERTEX_LOCATION_UV,
                                 .m_Slot = 0,
                                 .m_Format = VertexFormat::FLOAT2,
                                 .m_Offset = offsetof(ui::TextVertex, m_U) };
    pipeline.m_Attributes[2] = { .m_Location = VERTEX_LOCATION_COLOR,
                                 .m_Slot = 0,
                                 .m_Format = VertexFormat::UINT1,
                                 .m_Offset = offsetof(ui::TextVertex, m_Color) };
    pipeline.m_ColorFormat = targetFormat;
    pipeline.m_DepthFormat = TextureFormat::NONE;
    pipeline.m_IsDepthTestEnabled = false;
    pipeline.m_IsDepthWriteEnabled = false;
    pipeline.m_IsBackFaceCullingEnabled = false;
    pipeline.m_IsBlendEnabled = true;
    renderer.m_Pipeline = CreateGraphicsPipeline(device, pipeline);
    renderer.m_AtlasTexture = CreateTexture
    (
        device,
        { .m_DebugName = "MsdfAtlas",
          .m_Width = atlas.m_Width,
          .m_Height = atlas.m_Height,
          .m_Format = TextureFormat::RGBA8,
          .m_IsSampledOnly = true }
    );
    if (core::IsInvalidHandle(renderer.m_Pipeline) || core::IsInvalidHandle(renderer.m_AtlasTexture) ||
        !BeginFrame(device))
    {
        DestroyMsdfTextRenderer(renderer);
        return false;
    }
    // The atlas holds distances, not colours: RGBA8 UNORM (not sRGB) so the values reach the shader unchanged.
    UploadToTexture(device, renderer.m_AtlasTexture, atlas.m_Pixels.data(), atlas.m_Width, atlas.m_Height);
    return EndFrame(device, {}, nullptr);
}

void DestroyMsdfTextRenderer(MsdfTextRenderer& renderer)
{
    if (renderer.m_Device != nullptr)
    {
        Device& device = *renderer.m_Device;
        DestroyBuffer(device, renderer.m_Vertices);
        DestroyBuffer(device, renderer.m_Indices);
        DestroyTexture(device, renderer.m_AtlasTexture);
        DestroyGraphicsPipeline(device, renderer.m_Pipeline);
        DestroyShader(device, renderer.m_VertexShader);
        DestroyShader(device, renderer.m_FragmentShader);
    }
    renderer = MsdfTextRenderer{};
}

bool DrawMsdfText(
    MsdfTextRenderer& renderer,
    TextureHandle target,
    const f32 clearColor[4],
    const std::vector<ui::TextVertex>& vertices,
    const ui::TextStyle& style,
    u32 width,
    u32 height
)
{
    Device& device = *renderer.m_Device;
    const u32 glyphCount = static_cast<u32>(vertices.size() / ui::VERTICES_PER_GLYPH);
    if (glyphCount > 0)
    {
        if (!EnsureCapacity(renderer, glyphCount))
        {
            return false;
        }
        std::vector<u32> indices(static_cast<size_t>(glyphCount) * ui::INDICES_PER_GLYPH);
        for (u32 glyph = 0; glyph < glyphCount; ++glyph)
        {
            const u32 base = glyph * ui::VERTICES_PER_GLYPH;
            const u32 quad[ui::INDICES_PER_GLYPH] = { base, base + 1, base + 2, base, base + 2, base + 3 };
            for (u32 i = 0; i < ui::INDICES_PER_GLYPH; ++i)
            {
                indices[static_cast<size_t>(glyph) * ui::INDICES_PER_GLYPH + i] = quad[i];
            }
        }
        UploadToBuffer
        (
            device,
            renderer.m_Vertices,
            0,
            vertices.data(),
            static_cast<u32>(vertices.size() * TEXT_VERTEX_STRIDE)
        );
        UploadToBuffer(device, renderer.m_Indices, 0, indices.data(), static_cast<u32>(indices.size() * sizeof(u32)));
    }
    FlushUploads(device);  // the buffers must be on the GPU before the pass reads them
    SDL_GPUColorTargetInfo color = {};
    color.texture = GetNative(device, target);
    color.load_op = SDL_GPU_LOADOP_CLEAR;
    color.store_op = SDL_GPU_STOREOP_STORE;
    color.clear_color = { clearColor[0], clearColor[1], clearColor[2], clearColor[3] };
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(device.m_CommandBuffer, &color, 1, nullptr);
    if (pass == nullptr)
    {
        return false;
    }
    if (glyphCount > 0)
    {
        const f32 viewport[4] = { static_cast<f32>(width), static_cast<f32>(height), 0.0f, 0.0f };
        const ui::TextUniforms uniforms = ui::BuildTextUniforms(*renderer.m_Atlas, style);
        const TextureResource* atlasTexture = core::FindHandlePoolItem(device.m_Textures, renderer.m_AtlasTexture);
        const SDL_GPUBufferBinding vertexBinding = { .buffer = GetNative(device, renderer.m_Vertices), .offset = 0 };
        const SDL_GPUBufferBinding indexBinding = { .buffer = GetNative(device, renderer.m_Indices), .offset = 0 };
        const SDL_GPUTextureSamplerBinding atlasBinding = { .texture = atlasTexture->m_Native,
                                                            .sampler = atlasTexture->m_Sampler };
        SDL_BindGPUGraphicsPipeline(pass, GetNative(device, renderer.m_Pipeline));
        SDL_BindGPUVertexBuffers(pass, 0, &vertexBinding, 1);
        SDL_BindGPUIndexBuffer(pass, &indexBinding, SDL_GPU_INDEXELEMENTSIZE_32BIT);
        SDL_BindGPUFragmentSamplers(pass, 0, &atlasBinding, 1);
        SDL_PushGPUVertexUniformData(device.m_CommandBuffer, VERTEX_UNIFORM_SLOT, viewport, sizeof viewport);
        SDL_PushGPUFragmentUniformData(device.m_CommandBuffer, FRAGMENT_UNIFORM_SLOT, &uniforms, sizeof uniforms);
        SDL_DrawGPUIndexedPrimitives(pass, glyphCount * ui::INDICES_PER_GLYPH, 1, 0, 0, 0);
    }
    SDL_EndGPURenderPass(pass);
    return true;
}
}  // namespace render
