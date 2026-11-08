// source/render/ModelViewer.cpp
// The PBR model viewer: uploads, camera, one frame graph pass; see ModelViewer.h.
#include "ModelViewer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>
#include <core/Log.h>
#include <profile/Profile.h>

#include "TextureCache.h"
#include "TextureUpload.h"

namespace render
{
namespace
{
constexpr f32 VIEWER_CLEAR_COLOR[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
constexpr f32 FIT_MARGIN = 1.08f;  // how much room the model gets around its bounding sphere
constexpr u32 VERTEX_UNIFORM_SLOT_VIEW = 0;
constexpr u32 FRAGMENT_UNIFORM_SLOT_FRAME = 0;
constexpr u32 FRAGMENT_UNIFORM_SLOT_MATERIAL = 1;
constexpr u32 GRAPH_UNIFORM_SLOT_FRAME = 1;  // the generated material's parameter block owns slot 0
constexpr u32 SAMPLER_SLOT_SPECULAR = 5;
constexpr u32 SAMPLER_SLOT_BRDF = 6;

// Layouts of the constant buffers in Pbr.hlsl.
struct ViewConstantsVertex
{
    core::Mat4 m_ViewProjection;
    core::Mat4 m_InverseViewProjection;
    f32 m_WorldRows[12];
    f32 m_NormalRows[12];
};
static_assert(sizeof(ViewConstantsVertex) == 224);

struct FrameConstantsFragment
{
    f32 m_CameraPosition[4];
    f32 m_Sh[SH_COEFFICIENT_COUNT][4];
    f32 m_ExposureAndSpecularMip[4];
    core::Mat4 m_ShadowViewProjection;
    f32 m_ShadowParameters[4];  // depth bias (clip depth), normal offset (world units), 1 / resolution, 1 = shadow map valid
    f32 m_LightInfo[4];  // light count, PCF radius
    ShaderLight m_Lights[MAX_SHADER_LIGHTS];
};
// The HLSL mirror is FrameConstantsFragment in shaders/PbrLighting.hlsli (float4 / row_major float4x4 / PunctualLight, 16-byte
// aligned members): these offsets are what DXC lays out for it.
static_assert(offsetof(FrameConstantsFragment, m_Sh) == 16);
static_assert(offsetof(FrameConstantsFragment, m_ExposureAndSpecularMip) == 160);
static_assert(offsetof(FrameConstantsFragment, m_ShadowViewProjection) == 176);
static_assert(offsetof(FrameConstantsFragment, m_ShadowParameters) == 240);
static_assert(offsetof(FrameConstantsFragment, m_LightInfo) == 256);
static_assert(offsetof(FrameConstantsFragment, m_Lights) == 272);
static_assert(sizeof(FrameConstantsFragment) == 176 + 64 + 16 + 16 + MAX_SHADER_LIGHTS * 64);

constexpr u32 SAMPLER_SLOT_FIRST_EXTENSION = PBR_ENVIRONMENT_FIRST_REGISTER + PBR_ENVIRONMENT_REGISTER_COUNT;  // t8
static_assert(PbrRegisterOfSlot(PBR_SLOT_SPECULAR) == SAMPLER_SLOT_FIRST_EXTENSION);
static_assert(PbrRegisterOfSlot(PBR_SLOT_CLEARCOAT_NORMAL) + 1 == PBR_MODEL_SAMPLER_COUNT);
constexpr u32 FRAGMENT_UNIFORM_COUNT_MODEL = 2;  // frame constants, material constants
constexpr u32 SECOND_UV_STREAM_STRIDE = 2 * sizeof(f32);
constexpr u32 VERTEX_SLOT_SECOND_UV = 1;
constexpr u32 VERTEX_LOCATION_SECOND_UV = 3;
constexpr u32 VERTEX_SLOT_TANGENT = 2;
constexpr u32 VERTEX_LOCATION_TANGENT = 4;
constexpr u32 TANGENT_STREAM_STRIDE = 4 * sizeof(f32);

// The vertex layout of every pipeline that uses VSModel / VSShadow / VSShadowMask: stream 0 is Vertex, stream 1 the second UV set.
void FillModelVertexLayout(GraphicsPipelineDesc& desc)
{
    desc.m_Slots[0] = { .m_Stride = sizeof(Vertex), .m_IsPerInstance = false };
    desc.m_Slots[VERTEX_SLOT_SECOND_UV] = { .m_Stride = SECOND_UV_STREAM_STRIDE, .m_IsPerInstance = false };
    desc.m_Slots[VERTEX_SLOT_TANGENT] = { .m_Stride = TANGENT_STREAM_STRIDE, .m_IsPerInstance = false };
    desc.m_SlotCount = 3;
    desc.m_Attributes[0] = { .m_Location = 0, .m_Slot = 0, .m_Format = VertexFormat::FLOAT3, .m_Offset = offsetof(Vertex, m_Position) };
    desc.m_Attributes[1] = { .m_Location = 1, .m_Slot = 0, .m_Format = VertexFormat::FLOAT3, .m_Offset = offsetof(Vertex, m_Normal) };
    desc.m_Attributes[2] = { .m_Location = 2, .m_Slot = 0, .m_Format = VertexFormat::FLOAT2, .m_Offset = offsetof(Vertex, m_Uv) };
    desc.m_Attributes[3] = { .m_Location = VERTEX_LOCATION_SECOND_UV, .m_Slot = VERTEX_SLOT_SECOND_UV, .m_Format = VertexFormat::FLOAT2, .m_Offset = 0 };
    desc.m_Attributes[4] = { .m_Location = VERTEX_LOCATION_TANGENT, .m_Slot = VERTEX_SLOT_TANGENT, .m_Format = VertexFormat::FLOAT4, .m_Offset = 0 };
    desc.m_AttributeCount = 5;
}

SDL_GPUSamplerAddressMode ToSdl(SamplerWrap wrap)
{
    switch (wrap)
    {
        case SamplerWrap::MIRRORED_REPEAT:
            return SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT;
        case SamplerWrap::CLAMP_TO_EDGE:
            return SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        default:
            return SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    }
}

SDL_GPUFilter ToSdl(SamplerFilter filter)
{
    return filter == SamplerFilter::NEAREST ? SDL_GPU_FILTER_NEAREST : SDL_GPU_FILTER_LINEAR;
}

constexpr f32 SAMPLER_MAX_LOD = 1000.0f;

// An SDL sampler for a glTF sampler: wrap per axis, min / mag filter, mip filter, and no mip reads when the glTF minification
// filter has no mipmap part. Null on failure.
SDL_GPUSampler* CreateViewerSampler(Device& device, const ModelSampler& sampler)
{
    SDL_GPUSamplerCreateInfo info = {};
    info.min_filter = ToSdl(sampler.m_MinFilter);
    info.mag_filter = ToSdl(sampler.m_MagFilter);
    info.mipmap_mode = sampler.m_MipFilter == SamplerFilter::NEAREST ? SDL_GPU_SAMPLERMIPMAPMODE_NEAREST : SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
    info.address_mode_u = ToSdl(sampler.m_WrapU);
    info.address_mode_v = ToSdl(sampler.m_WrapV);
    info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    info.max_lod = sampler.m_UsesMips ? SAMPLER_MAX_LOD : 0.0f;
    return SDL_CreateGPUSampler(device.m_Native, &info);
}

bool ReadBlob(const char* directory, const char* entry, const char* extension, std::vector<u8>& out)
{
    char path[512];
    std::snprintf(path, sizeof path, "%s/Pbr.%s.%s", directory, entry, extension);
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

// Inverse of a general 4x4 matrix (row-major) by cofactors; the identity when singular.
core::Mat4 Invert(const core::Mat4& m)
{
    const f32* a = m.m_Values;
    f32 inverse[16];
    inverse[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] +
                 a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inverse[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] -
                 a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inverse[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] +
                 a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inverse[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] -
                  a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inverse[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] -
                 a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inverse[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] +
                 a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inverse[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] -
                 a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inverse[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] +
                  a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inverse[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] +
                 a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inverse[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] -
                 a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inverse[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] +
                  a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inverse[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] -
                  a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inverse[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] -
                 a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inverse[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] +
                 a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inverse[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] -
                  a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inverse[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] +
                  a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    const f32 determinant = a[0] * inverse[0] + a[1] * inverse[4] + a[2] * inverse[8] + a[3] * inverse[12];
    core::Mat4 out;
    if (std::fabs(determinant) < 1e-20f)
    {
        return out;
    }
    for (u32 i = 0; i < 16; ++i)
    {
        out.m_Values[i] = inverse[i] / determinant;
    }
    return out;
}

// Rows of the cofactor matrix of the linear part of `world`: the inverse transpose up to the determinant, which the shader
// removes by normalising. The fourth column is 0.
void ComputeNormalRows(const core::Affine& world, f32 (&rows)[12])
{
    const core::Vec3 r0 = { world.m_Values[0], world.m_Values[1], world.m_Values[2] };
    const core::Vec3 r1 = { world.m_Values[4], world.m_Values[5], world.m_Values[6] };
    const core::Vec3 r2 = { world.m_Values[8], world.m_Values[9], world.m_Values[10] };
    const core::Vec3 c0 = Cross(r1, r2);
    const core::Vec3 c1 = Cross(r2, r0);
    const core::Vec3 c2 = Cross(r0, r1);
    const core::Vec3 cofactors[3] = { c0, c1, c2 };
    for (u32 row = 0; row < 3; ++row)
    {
        rows[row * 4 + 0] = cofactors[row].m_X;
        rows[row * 4 + 1] = cofactors[row].m_Y;
        rows[row * 4 + 2] = cofactors[row].m_Z;
        rows[row * 4 + 3] = 0.0f;
    }
}

// A 1 x 1 texture of one colour; its pixel is uploaded by ViewerSetModel (uploads need a frame, creation does not have one).
TextureHandle CreateSolidTexture(ModelViewer& viewer, const char* name)
{
    return CreateTexture
    (
        *viewer.m_Device,
        { .m_DebugName = name, .m_Width = 1, .m_Height = 1, .m_Format = TextureFormat::RGBA8, .m_IsSampledOnly = true }
    );
}

// A model image with a full mip chain, compressed to the best format the device samples (BC7/BC5/BC4, ASTC 4x4;
// TextureCompression.h) through the cache directory when the viewer has one. Images that stay RGBA8 use the prepared mip
// chain (BuildModelMipChains) and are uploaded level by level.
TextureHandle CreateImageTexture(
    ModelViewer& viewer,
    const ModelImage& image,
    const ImageMipChain& chain,
    TextureRole role,
    jobs::JobSystem* jobs
)
{
    const TextureCodecSupport support = viewer.m_IsTextureCompressionEnabled
                                            ? QueryTextureCodecSupport(viewer.m_Device->m_Capabilities)
                                            : TextureCodecSupport{};
    const TextureFormatChoice format = ChooseTextureFormat(support, role, image.m_IsSrgb, image.m_Width, image.m_Height);
    if (format.m_Codec != TextureCodec::RGBA8)
    {
        const CompressOptions options = { .m_Quality = viewer.m_TextureQuality, .m_Jobs = jobs };
        CompressedTexture compressed;
        if (LoadOrCompressTexture(
                viewer.m_TextureCacheDirectory,
                image.m_Rgba.data(),
                image.m_Width,
                image.m_Height,
                role,
                format,
                options,
                compressed,
                nullptr
            ))
        {
            return CreateTextureFromCompressed(*viewer.m_Device, compressed, "ModelImage");
        }
    }
    const TextureHandle texture = CreateTexture
    (
        *viewer.m_Device,
        { .m_DebugName = "ModelImage",
          .m_Width = image.m_Width,
          .m_Height = image.m_Height,
          .m_Format = image.m_IsSrgb ? TextureFormat::RGBA8_SRGB : TextureFormat::RGBA8,
          .m_MipLevels = static_cast<u32>(chain.m_Levels.size()),
          .m_IsSampledOnly = true }
    );
    if (core::IsInvalidHandle(texture))
    {
        return texture;
    }
    for (u32 level = 0; level < chain.m_Levels.size(); ++level)
    {
        const u32 width = chain.m_Widths[level];
        const u32 height = chain.m_Heights[level];
        UploadToTextureLevel(*viewer.m_Device, texture, chain.m_Levels[level].data(), width * height * 4, width, height, level, 0);
    }
    return texture;
}

void ReleaseModel(ModelViewer& viewer)
{
    Device& device = *viewer.m_Device;
    for (const TextureHandle texture : viewer.m_ModelTextures)
    {
        DestroyTexture(device, texture);
    }
    viewer.m_ModelTextures.clear();
    DestroyBuffer(device, viewer.m_Vertices);
    DestroyBuffer(device, viewer.m_Indices);
    DestroyBuffer(device, viewer.m_SecondUvs);
    DestroyBuffer(device, viewer.m_TangentStream);
    viewer.m_TangentStream = {};
    viewer.m_Vertices = {};
    viewer.m_Indices = {};
    viewer.m_SecondUvs = {};
    for (SDL_GPUSampler* sampler : viewer.m_Samplers)
    {
        SDL_ReleaseGPUSampler(device.m_Native, sampler);
    }
    viewer.m_Samplers.clear();
    viewer.m_Draws.clear();
    viewer.m_LodRanges.clear();
    viewer.m_LodErrors.clear();
    viewer.m_Materials.clear();
    for (const LightHandle light : viewer.m_ModelLights)
    {
        RemoveLight(viewer.m_Lights, light);
    }
    viewer.m_ModelLights.clear();
}
}  // namespace

bool CreateModelViewer(ModelViewer& viewer, Device& device, u32 width, u32 height, const char* shaderDirectory)
{
    viewer = ModelViewer{};
    viewer.m_Device = &device;
    viewer.m_Width = width;
    viewer.m_ShaderDirectory = shaderDirectory;
    viewer.m_Height = height;
    viewer.m_ModelVertexShader = LoadShader(device, shaderDirectory, "VSModel", ShaderStage::VERTEX, 1, 0);
    viewer.m_ModelFragment =
        LoadShader(device, shaderDirectory, "PSModel", ShaderStage::FRAGMENT, FRAGMENT_UNIFORM_COUNT_MODEL, PBR_MODEL_SAMPLER_COUNT);
    viewer.m_Lights = CreateLightTable();
    viewer.m_ShadowVertexShader = LoadShader(device, shaderDirectory, "VSShadow", ShaderStage::VERTEX, 1, 0);
    viewer.m_ShadowFragmentShader = LoadShader(device, shaderDirectory, "PSShadow", ShaderStage::FRAGMENT, 0, 0);
    viewer.m_ShadowMaskVertexShader = LoadShader(device, shaderDirectory, "VSShadowMask", ShaderStage::VERTEX, 1, 0);
    viewer.m_ShadowMaskFragmentShader = LoadShader(device, shaderDirectory, "PSShadowMask", ShaderStage::FRAGMENT, FRAGMENT_UNIFORM_COUNT_MODEL, 1);
    viewer.m_BackgroundVertex = LoadShader(device, shaderDirectory, "VSBackground", ShaderStage::VERTEX, 1, 0);
    viewer.m_BackgroundFragment =
        LoadShader(device, shaderDirectory, "PSBackground", ShaderStage::FRAGMENT, 1, VIEWER_TEXTURE_SLOT_COUNT);
    viewer.m_ColorTarget = CreateTexture
    (
        device,
        { .m_DebugName = "ViewerColor", .m_Width = width, .m_Height = height, .m_Format = TextureFormat::RGBA8 }
    );
    GraphicsPipelineDesc modelPipeline;
    modelPipeline.m_DebugName = "pbr model";
    modelPipeline.m_VertexShader = viewer.m_ModelVertexShader;
    modelPipeline.m_FragmentShader = viewer.m_ModelFragment;
    FillModelVertexLayout(modelPipeline);
    // The shadow pass draws the same vertices into a depth-only target; both faces cast, so thin geometry does not leak light.
    GraphicsPipelineDesc shadowPipeline = modelPipeline;
    shadowPipeline.m_DebugName = "pbr shadow";
    shadowPipeline.m_VertexShader = viewer.m_ShadowVertexShader;
    shadowPipeline.m_FragmentShader = viewer.m_ShadowFragmentShader;
    shadowPipeline.m_ColorFormat = TextureFormat::NONE;
    shadowPipeline.m_IsBackFaceCullingEnabled = false;
    viewer.m_ShadowPipeline = CreateGraphicsPipeline(device, shadowPipeline);
    shadowPipeline.m_DebugName = "pbr shadow masked";
    shadowPipeline.m_VertexShader = viewer.m_ShadowMaskVertexShader;
    shadowPipeline.m_FragmentShader = viewer.m_ShadowMaskFragmentShader;
    viewer.m_ShadowMaskPipeline = CreateGraphicsPipeline(device, shadowPipeline);
    viewer.m_ShadowMap = CreateTexture
    (
        device,
        { .m_DebugName = "ViewerShadowMap",
          .m_Width = viewer.m_Shadow.m_Resolution,
          .m_Height = viewer.m_Shadow.m_Resolution,
          .m_Format = TextureFormat::D32F,
          .m_IsSampledDepth = true }
    );
    viewer.m_ModelPipeline = CreateGraphicsPipeline(device, modelPipeline);
    modelPipeline.m_DebugName = "pbr model double sided";
    modelPipeline.m_IsBackFaceCullingEnabled = false;
    viewer.m_ModelPipelineDoubleSided = CreateGraphicsPipeline(device, modelPipeline);
    // Blended materials: the same shaders with source-alpha blending and no depth writes (they test against the opaque depth).
    modelPipeline.m_DebugName = "pbr model blend double sided";
    modelPipeline.m_IsBlendEnabled = true;
    modelPipeline.m_IsDepthWriteEnabled = false;
    viewer.m_BlendPipelineDoubleSided = CreateGraphicsPipeline(device, modelPipeline);
    modelPipeline.m_DebugName = "pbr model blend";
    modelPipeline.m_IsBackFaceCullingEnabled = true;
    viewer.m_BlendPipeline = CreateGraphicsPipeline(device, modelPipeline);
    GraphicsPipelineDesc background;
    background.m_DebugName = "pbr background";
    background.m_VertexShader = viewer.m_BackgroundVertex;
    background.m_FragmentShader = viewer.m_BackgroundFragment;
    background.m_IsDepthTestEnabled = false;
    background.m_IsDepthWriteEnabled = false;
    background.m_IsBackFaceCullingEnabled = false;
    viewer.m_BackgroundPipeline = CreateGraphicsPipeline(device, background);
    viewer.m_DefaultWhite = CreateSolidTexture(viewer, "ViewerWhite");
    viewer.m_DefaultNormal = CreateSolidTexture(viewer, "ViewerFlatNormal");
    // The default textures are uploaded in a short frame of their own.
    const bool ok =
        !core::IsInvalidHandle(viewer.m_ModelVertexShader) && !core::IsInvalidHandle(viewer.m_ModelFragment) &&
        !core::IsInvalidHandle(viewer.m_BackgroundVertex) && !core::IsInvalidHandle(viewer.m_BackgroundFragment) &&
        !core::IsInvalidHandle(viewer.m_ModelPipeline) && !core::IsInvalidHandle(viewer.m_ModelPipelineDoubleSided) &&
        !core::IsInvalidHandle(viewer.m_BackgroundPipeline) && !core::IsInvalidHandle(viewer.m_ColorTarget) &&
        !core::IsInvalidHandle(viewer.m_ShadowPipeline) && !core::IsInvalidHandle(viewer.m_ShadowMap) &&
        !core::IsInvalidHandle(viewer.m_ShadowMaskPipeline) && !core::IsInvalidHandle(viewer.m_BlendPipeline) &&
        !core::IsInvalidHandle(viewer.m_BlendPipelineDoubleSided);
    if (!ok)
    {
        DestroyModelViewer(viewer);
    }
    return ok;
}

void DestroyModelViewer(ModelViewer& viewer)
{
    if (viewer.m_Device != nullptr)
    {
        Device& device = *viewer.m_Device;
        ReleaseModel(viewer);
        DestroyTexture(device, viewer.m_SpecularCube);
        DestroyTexture(device, viewer.m_BrdfLut);
        DestroyTexture(device, viewer.m_DefaultWhite);
        DestroyTexture(device, viewer.m_DefaultNormal);
        DestroyTexture(device, viewer.m_ColorTarget);
        DestroyTexture(device, viewer.m_ShadowMap);
        DestroyGraphicsPipeline(device, viewer.m_ShadowPipeline);
        DestroyShader(device, viewer.m_ShadowVertexShader);
        DestroyShader(device, viewer.m_ShadowFragmentShader);
        DestroyGraphicsPipeline(device, viewer.m_ShadowMaskPipeline);
        DestroyShader(device, viewer.m_ShadowMaskVertexShader);
        DestroyShader(device, viewer.m_ShadowMaskFragmentShader);
        DestroyGraphicsPipeline(device, viewer.m_BlendPipeline);
        DestroyGraphicsPipeline(device, viewer.m_BlendPipelineDoubleSided);
        DestroyLightTable(viewer.m_Lights);
        DestroyGraphicsPipeline(device, viewer.m_ModelPipeline);
        DestroyGraphicsPipeline(device, viewer.m_ModelPipelineDoubleSided);
        DestroyGraphicsPipeline(device, viewer.m_GraphPipeline);
        DestroyGraphicsPipeline(device, viewer.m_GraphPipelineBothSides);
        DestroyShader(device, viewer.m_GraphFragmentShader);
        for (const TextureHandle texture : viewer.m_GraphTextures)
        {
            DestroyTexture(device, texture);
        }
        DestroyGraphicsPipeline(device, viewer.m_BackgroundPipeline);
        DestroyShader(device, viewer.m_ModelVertexShader);
        DestroyShader(device, viewer.m_ModelFragment);
        DestroyShader(device, viewer.m_BackgroundVertex);
        DestroyShader(device, viewer.m_BackgroundFragment);
        DestroyGpuPool(viewer.m_FrameGraphGpuPool, device);
    }
    viewer = ModelViewer{};
}

void ViewerSetInstanceTransforms(ModelViewer& viewer, std::span<const core::Affine> worlds, std::span<const u8> shown)
{
    const size_t count = std::min(viewer.m_Draws.size(), worlds.size());
    for (size_t i = 0; i < count; ++i)
    {
        ViewerDraw& draw = viewer.m_Draws[i];
        draw.m_WorldFromLocal = worlds[i];
        ComputeNormalRows(worlds[i], draw.m_NormalRows);
        draw.m_WorldCenter = core::TransformPoint(worlds[i], draw.m_LocalCenter);
        draw.m_IsVisible = i >= shown.size() || shown[i] != 0;
    }
}

bool ViewerSetModel(ModelViewer& viewer, const ModelAsset& model, jobs::JobSystem* jobs)
{
    PROFILE_ZONE("render::ViewerSetModel");
    Device& device = *viewer.m_Device;
    ReleaseModel(viewer);
    if (model.m_Instances.empty())
    {
        return false;
    }
    // One vertex buffer and one index buffer for all primitives; each primitive remembers its slice.
    std::vector<Vertex> vertices;
    std::vector<f32> secondUvs;  // two floats per vertex, zero where the primitive has no TEXCOORD_1
    std::vector<f32> tangents;  // four floats per vertex, zero where the primitive has no tangents (the shader then derives the frame)
    std::vector<u32> indices;
    std::vector<ViewerDraw> primitiveSlices(model.m_Primitives.size());
    for (size_t p = 0; p < model.m_Primitives.size(); ++p)
    {
        const MeshGeometry& mesh = model.m_Primitives[p].m_Mesh;
        primitiveSlices[p].m_BaseVertex = static_cast<i32>(vertices.size());
        primitiveSlices[p].m_FirstIndex = static_cast<u32>(indices.size());
        primitiveSlices[p].m_IndexCount = static_cast<u32>(mesh.m_Indices.size());
        vertices.insert(vertices.end(), mesh.m_Vertices.begin(), mesh.m_Vertices.end());
        const size_t secondFirst = secondUvs.size();
        secondUvs.resize(secondFirst + mesh.m_Vertices.size() * 2, 0.0f);
        const std::vector<f32>& sourceUvs = model.m_Primitives[p].m_SecondUv;
        if (sourceUvs.size() == mesh.m_Vertices.size() * 2)
        {
            std::copy(sourceUvs.begin(), sourceUvs.end(), secondUvs.begin() + static_cast<std::ptrdiff_t>(secondFirst));
        }
        const size_t tangentFirst = tangents.size();
        tangents.resize(tangentFirst + mesh.m_Vertices.size() * 4, 0.0f);
        if (model.m_Primitives[p].m_Tangents.size() == mesh.m_Vertices.size() * 4)
        {
            std::copy(model.m_Primitives[p].m_Tangents.begin(), model.m_Primitives[p].m_Tangents.end(), tangents.begin() + static_cast<std::ptrdiff_t>(tangentFirst));
        }
        indices.insert(indices.end(), mesh.m_Indices.begin(), mesh.m_Indices.end());
        // Simplified levels (MeshOptimize.h) follow the full mesh in the shared index buffer and use the same vertices.
        const ModelPrimitive& source = model.m_Primitives[p];
        primitiveSlices[p].m_FirstLod = static_cast<u32>(viewer.m_LodRanges.size());
        primitiveSlices[p].m_LodCount = static_cast<u32>(source.m_Lods.size());
        const u32 lodBase = static_cast<u32>(indices.size());
        indices.insert(indices.end(), source.m_LodIndices.begin(), source.m_LodIndices.end());
        for (const MeshLod& lod : source.m_Lods)
        {
            viewer.m_LodRanges.push_back({ .m_FirstIndex = lodBase + lod.m_FirstIndex, .m_IndexCount = lod.m_IndexCount, .m_Error = lod.m_Error });
            viewer.m_LodErrors.push_back(lod.m_Error);
        }
    }
    viewer.m_Vertices = CreateBuffer
    (
        device,
        { .m_DebugName = "ViewerVertices",
          .m_Size = static_cast<u32>(vertices.size() * sizeof(Vertex)),
          .m_Usage = BUFFER_USAGE_VERTEX }
    );
    viewer.m_Indices = CreateBuffer
    (
        device,
        { .m_DebugName = "ViewerIndices",
          .m_Size = static_cast<u32>(indices.size() * sizeof(u32)),
          .m_Usage = BUFFER_USAGE_INDEX }
    );
    viewer.m_SecondUvs = CreateBuffer
    (
        device,
        { .m_DebugName = "ViewerSecondUvs",
          .m_Size = static_cast<u32>(secondUvs.size() * sizeof(f32)),
          .m_Usage = BUFFER_USAGE_VERTEX }
    );
    viewer.m_TangentStream = CreateBuffer
    (
        device,
        { .m_DebugName = "ViewerTangents",
          .m_Size = static_cast<u32>(tangents.size() * sizeof(f32)),
          .m_Usage = BUFFER_USAGE_VERTEX }
    );
    // CPU work before the frame starts: the mip chains of all images, one task per image when the app gave a job system.
    const std::vector<ImageMipChain> mipChains = BuildModelMipChains(model, jobs);
    if (!BeginFrame(device))
    {
        return false;
    }
    UploadToBuffer(device, viewer.m_SecondUvs, 0, secondUvs.data(), static_cast<u32>(secondUvs.size() * sizeof(f32)));
    UploadToBuffer(device, viewer.m_TangentStream, 0, tangents.data(), static_cast<u32>(tangents.size() * sizeof(f32)));
    UploadToBuffer(device, viewer.m_Vertices, 0, vertices.data(), static_cast<u32>(vertices.size() * sizeof(Vertex)));
    UploadToBuffer(device, viewer.m_Indices, 0, indices.data(), static_cast<u32>(indices.size() * sizeof(u32)));
    // The default textures are uploaded again here (cheap) so they are on the GPU before the first draw.
    const u8 white[4] = { 255, 255, 255, 255 };
    const u8 flat[4] = { 128, 128, 255, 255 };
    UploadToTexture(device, viewer.m_DefaultWhite, white, 1, 1);
    UploadToTexture(device, viewer.m_DefaultNormal, flat, 1, 1);
    const std::vector<TextureRole> imageRoles = ClassifyModelImages(model);
    std::vector<TextureHandle> imageTextures(model.m_Images.size());
    for (size_t i = 0; i < model.m_Images.size(); ++i)
    {
        const ModelImage& image = model.m_Images[i];
        if (!image.m_Rgba.empty())
        {
            imageTextures[i] = CreateImageTexture(viewer, image, mipChains[i], imageRoles[i], jobs);
            viewer.m_ModelTextures.push_back(imageTextures[i]);
        }
    }
    // Samplers: one per glTF sampler of the file, then the default (repeat, linear, mips) for textures without one.
    for (const ModelSampler& source : model.m_Samplers)
    {
        viewer.m_Samplers.push_back(CreateViewerSampler(device, source));
    }
    const u32 defaultSampler = static_cast<u32>(viewer.m_Samplers.size());
    viewer.m_Samplers.push_back(CreateViewerSampler(device, ModelSampler{}));
    // Textures that a slot does not fill read a neutral texture: flat for normal maps, white for everything else.
    const auto fillTextures = [&](ViewerMaterial& target, const ModelMaterial& source)
    {
        for (u32 slot = 0; slot < PBR_TEXTURE_SLOT_COUNT; ++slot)
        {
            const ModelTextureSlot& texture = PbrSlotOf(source, slot);
            const bool isNormal = slot == PBR_SLOT_NORMAL || slot == PBR_SLOT_CLEARCOAT_NORMAL;
            const bool hasImage = texture.m_Image != NO_INDEX && texture.m_Image < imageTextures.size() &&
                                  !core::IsInvalidHandle(imageTextures[texture.m_Image]);
            target.m_Textures[slot] = hasImage ? imageTextures[texture.m_Image] : (isNormal ? viewer.m_DefaultNormal : viewer.m_DefaultWhite);
            target.m_Samplers[slot] = texture.m_Sampler < model.m_Samplers.size() ? texture.m_Sampler : defaultSampler;
        }
    };
    viewer.m_Materials.reserve(model.m_Materials.size() + 1);
    for (const ModelMaterial& source : model.m_Materials)
    {
        ViewerMaterial material;
        material.m_Constants = PackPbrMaterial(source);
        fillTextures(material, source);
        material.m_AlphaMode = source.m_AlphaMode;
        material.m_IsDoubleSided = source.m_IsDoubleSided;
        viewer.m_Materials.push_back(material);
    }
    // The material for primitives that name none: a neutral dielectric, so a file without materials looks reasonable (the glTF
    // default, white and fully metallic and rough, would be harsh).
    ModelMaterial neutral;
    neutral.m_Name = "default";
    neutral.m_BaseColor[0] = neutral.m_BaseColor[1] = neutral.m_BaseColor[2] = 0.8f;
    neutral.m_Metallic = 0.0f;
    neutral.m_Roughness = 0.5f;
    ViewerMaterial fallback;
    fallback.m_Constants = PackPbrMaterial(neutral);
    fillTextures(fallback, neutral);
    const u32 fallbackIndex = static_cast<u32>(viewer.m_Materials.size());
    viewer.m_Materials.push_back(fallback);
    for (const ModelInstance& instance : model.m_Instances)
    {
        ViewerDraw draw = primitiveSlices[instance.m_Primitive];
        const u32 materialIndex =
            instance.m_Material != NO_INDEX ? instance.m_Material : model.m_Primitives[instance.m_Primitive].m_Material;
        draw.m_Material = materialIndex != NO_INDEX && materialIndex < fallbackIndex ? materialIndex : fallbackIndex;
        draw.m_WorldFromLocal = instance.m_WorldFromLocal;
        draw.m_WorldScale = core::MaxAxisScale(instance.m_WorldFromLocal);
        draw.m_LocalCenter = model.m_Primitives[instance.m_Primitive].m_Mesh.m_BoundingSphere.m_Center;
        draw.m_WorldCenter = core::TransformPoint(instance.m_WorldFromLocal, draw.m_LocalCenter);
        ComputeNormalRows(instance.m_WorldFromLocal, draw.m_NormalRows);
        viewer.m_Draws.push_back(draw);
    }
    viewer.m_BoundingSphere = model.m_BoundingSphere;
    for (const LightRecord& light : model.m_Lights)
    {
        const LightHandle handle = AddLight(viewer.m_Lights, light);
        if (!core::IsInvalidHandle(handle))
        {
            viewer.m_ModelLights.push_back(handle);
        }
    }
    return EndFrame(device, {}, nullptr);
}

bool ViewerSetEnvironment(ModelViewer& viewer, const BakedIbl& ibl)
{
    PROFILE_ZONE("render::ViewerSetEnvironment");
    Device& device = *viewer.m_Device;
    DestroyTexture(device, viewer.m_SpecularCube);
    DestroyTexture(device, viewer.m_BrdfLut);
    viewer.m_SpecularCube = CreateTexture
    (
        device,
        { .m_DebugName = "EnvironmentSpecular",
          .m_Width = ibl.m_SpecularSize,
          .m_Height = ibl.m_SpecularSize,
          .m_Format = TextureFormat::RGBA16F,
          .m_Type = TextureType::TEXTURE_CUBE,
          .m_MipLevels = ibl.m_SpecularMipCount,
          .m_IsSampledOnly = true }
    );
    viewer.m_BrdfLut = CreateTexture
    (
        device,
        { .m_DebugName = "BrdfTable",
          .m_Width = ibl.m_LutSize,
          .m_Height = ibl.m_LutSize,
          .m_Format = TextureFormat::RGBA16F,
          .m_IsSampledOnly = true }
    );
    if (core::IsInvalidHandle(viewer.m_SpecularCube) || core::IsInvalidHandle(viewer.m_BrdfLut) || !BeginFrame(device))
    {
        return false;
    }
    std::vector<u16> half;
    for (u32 mip = 0; mip < ibl.m_SpecularMipCount; ++mip)
    {
        const u32 size = SpecularMipSize(ibl, mip);
        const size_t faceFloats = static_cast<size_t>(size) * size * 4;
        half.resize(faceFloats);
        for (u32 face = 0; face < CUBE_FACE_COUNT; ++face)
        {
            const f32* source = ibl.m_PrefilteredSpecular.data() + SpecularMipOffset(ibl, mip) + faceFloats * face;
            for (size_t i = 0; i < faceFloats; ++i)
            {
                half[i] = FloatToHalf(source[i]);
            }
            UploadToTextureLevel
            (
                device,
                viewer.m_SpecularCube,
                half.data(),
                static_cast<u32>(faceFloats * 2),
                size,
                size,
                mip,
                face
            );
        }
    }
    half.assign(static_cast<size_t>(ibl.m_LutSize) * ibl.m_LutSize * 4, 0);
    for (size_t i = 0; i < static_cast<size_t>(ibl.m_LutSize) * ibl.m_LutSize; ++i)
    {
        half[i * 4 + 0] = FloatToHalf(ibl.m_BrdfLut[i * 2 + 0]);
        half[i * 4 + 1] = FloatToHalf(ibl.m_BrdfLut[i * 2 + 1]);
        half[i * 4 + 3] = FloatToHalf(1.0f);
    }
    UploadToTextureLevel
    (
        device,
        viewer.m_BrdfLut,
        half.data(),
        static_cast<u32>(half.size() * 2),
        ibl.m_LutSize,
        ibl.m_LutSize,
        0,
        0
    );
    std::memcpy(viewer.m_ShIrradiance, ibl.m_ShIrradiance, sizeof viewer.m_ShIrradiance);
    viewer.m_SpecularMipCount = ibl.m_SpecularMipCount;
    return EndFrame(device, {}, nullptr);
}

namespace
{
// Appended to the generated material HLSL. Uses MaterialInputs / MaterialSurface / EvaluateMaterial from it and ShadePbr from
// PbrLighting.hlsli; the varyings match VSModel of Pbr.hlsl, which is the vertex shader of the graph pipeline too.
const char* const GRAPH_MATERIAL_WRAPPER_HLSL = R"(
// ---------------------------------------------------------------- model viewer wrapper (source/render/ModelViewer.cpp)
struct GraphVaryings
{
    float4 clip : SV_Position;
    float3 worldPosition : TEXCOORD0;
    float3 worldNormal : TEXCOORD1;
    float2 uv : TEXCOORD2;
};

float4 PSGraph(GraphVaryings v) : SV_Target0
{
    MaterialInputs mi;
    mi.uv = v.uv;
    mi.normal = normalize(v.worldNormal);
    mi.position = v.worldPosition;
    mi.view = normalize(g_Frame.cameraPosition.xyz - v.worldPosition);
    if (dot(mi.normal, mi.view) < 0.0)
    {
        mi.normal = -mi.normal;
    }
    const MaterialSurface s = EvaluateMaterial(mi);
    const float ior = max(s.specular_ior, 1.0);
    const float f0Dielectric = ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0));
    const float3 n = dot(s.geometry_normal, s.geometry_normal) > 0.0 ? normalize(s.geometry_normal) : mi.normal;
    const float3 color = ShadePbr(s.base_color, saturate(s.base_metalness), clamp(s.specular_roughness, 0.04, 1.0), f0Dielectric, v.worldPosition, n, mi.view, 1.0, s.emission_color);
    return float4(ToDisplay(color), 1.0);
}
)";

constexpr u32 GRAPH_KEY_PART = 0;

bool ReadTextFile(const std::string& path, std::string& out)
{
    size_t size = 0;
    void* data = SDL_LoadFile(path.c_str(), &size);
    if (data == nullptr)
    {
        return false;
    }
    out.assign(static_cast<const char*>(data), size);
    SDL_free(data);
    return true;
}
}  // namespace

void ViewerSetGraphMaterial(
    ModelViewer& viewer,
    material::ShaderService& service,
    u64 key,
    const std::string& materialHlsl,
    const std::vector<material::Vec4>& params
)
{
    PrepareMaterialCompilerEnvironment();
    std::string lighting;
    if (!ReadTextFile(viewer.m_ShaderDirectory + "/PbrLighting.hlsli", lighting))
    {
        viewer.m_GraphState = MaterialProgramState::FAILED;
        viewer.m_GraphError = "PbrLighting.hlsli not found in the shader directory";
        return;
    }
    viewer.m_GraphService = &service;
    viewer.m_GraphKey = key;
    const size_t slots = std::max<size_t>(params.size(), 1);
    viewer.m_GraphPendingParameters.assign(slots * 4, 0.0f);
    for (size_t i = 0; i < params.size(); ++i)
    {
        viewer.m_GraphPendingParameters[i * 4 + 0] = params[i].m_X;
        viewer.m_GraphPendingParameters[i * 4 + 1] = params[i].m_Y;
        viewer.m_GraphPendingParameters[i * 4 + 2] = params[i].m_Z;
        viewer.m_GraphPendingParameters[i * 4 + 3] = params[i].m_W;
    }
    if (core::IsInvalidHandle(viewer.m_GraphPipeline))
    {
        viewer.m_GraphParameters = viewer.m_GraphPendingParameters;  // nothing draws with an older layout yet
    }
    // The frame constants of the viewer take fragment slot 1 here: slot 0 belongs to the generated MaterialParams block.
    const std::string text = "#define PRISMLAB_PBR_FRAME_REGISTER b1\n#define PRISMLAB_PBR_FRAME_BINDING 1\n" +
                             lighting + MaterialTextureDeclarations() + materialHlsl + GRAPH_MATERIAL_WRAPPER_HLSL;
    material::SubmitShader
    (
        service,
        { .m_Key = key * 2 + GRAPH_KEY_PART,
          .m_Hlsl = text,
          .m_Target = MaterialShaderTarget(*viewer.m_Device),
          .m_EntryPoint = "PSGraph",
          .m_Profile = "ps_6_0" }
    );
    viewer.m_GraphState = MaterialProgramState::COMPILING;
}

void ViewerSetGraphParameter(ModelViewer& viewer, u32 slot, const material::Vec4& value)
{
    for (std::vector<f32>* block : { &viewer.m_GraphParameters, &viewer.m_GraphPendingParameters })
    {
        if (slot * 4 + 3 < block->size())
        {
            (*block)[slot * 4 + 0] = value.m_X;
            (*block)[slot * 4 + 1] = value.m_Y;
            (*block)[slot * 4 + 2] = value.m_Z;
            (*block)[slot * 4 + 3] = value.m_W;
        }
    }
}

void ViewerUseGraphMaterial(ModelViewer& viewer, bool use)
{
    viewer.m_UsesGraphMaterial = use;
}

bool ViewerSetGraphTexture(ModelViewer& viewer, u32 slot, const u8* rgba, u32 width, u32 height)
{
    Device& device = *viewer.m_Device;
    if (slot >= MATERIAL_TEXTURE_SLOT_COUNT)
    {
        return false;
    }
    DestroyTexture(device, viewer.m_GraphTextures[slot]);
    viewer.m_GraphTextures[slot] = CreateTexture
    (
        device,
        { .m_DebugName = "GraphTexture", .m_Width = width, .m_Height = height, .m_Format = TextureFormat::RGBA8 }
    );
    if (core::IsInvalidHandle(viewer.m_GraphTextures[slot]) || !BeginFrame(device))
    {
        return false;
    }
    UploadToTexture(device, viewer.m_GraphTextures[slot], rgba, width, height);
    return EndFrame(device, {}, nullptr);
}

MaterialProgramState ViewerPollGraphMaterial(ModelViewer& viewer)
{
    if (viewer.m_GraphService == nullptr || viewer.m_GraphState == MaterialProgramState::EMPTY)
    {
        return viewer.m_GraphState;
    }
    Device& device = *viewer.m_Device;
    material::ShaderResult result;
    material::QueryShader
    (
        *viewer.m_GraphService,
        viewer.m_GraphKey * 2 + GRAPH_KEY_PART,
        MaterialShaderTarget(device),
        &result
    );
    if (result.m_State == material::ShaderState::COMPILING)
    {
        viewer.m_GraphState = MaterialProgramState::COMPILING;
        return viewer.m_GraphState;
    }
    if (result.m_State == material::ShaderState::FAILED)
    {
        viewer.m_GraphError = result.m_Error;
        viewer.m_GraphState = MaterialProgramState::FAILED;  // the previous pipeline (last known good) stays
        return viewer.m_GraphState;
    }
    if (result.m_State != material::ShaderState::READY)
    {
        return viewer.m_GraphState;
    }
    if (result.m_Hash == viewer.m_GraphBlobHash && !core::IsInvalidHandle(viewer.m_GraphPipeline))
    {
        viewer.m_GraphState = MaterialProgramState::READY;
        return viewer.m_GraphState;
    }
    DestroyGraphicsPipeline(device, viewer.m_GraphPipeline);
    DestroyGraphicsPipeline(device, viewer.m_GraphPipelineBothSides);
    DestroyShader(device, viewer.m_GraphFragmentShader);
    // The blob is already for this device backend, so it goes into both slots; CreateShader picks one.
    viewer.m_GraphFragmentShader = CreateShader
    (
        device,
        { .m_DebugName = "PSGraph",
          .m_Stage = ShaderStage::FRAGMENT,
          .m_EntryPoint = "PSGraph",
          .m_Spirv = result.m_Blob.data(),
          .m_SpirvSize = static_cast<u32>(result.m_Blob.size()),
          .m_Dxil = result.m_Blob.data(),
          .m_DxilSize = static_cast<u32>(result.m_Blob.size()),
          .m_UniformBufferCount = 2,
          .m_SamplerCount = VIEWER_TEXTURE_SLOT_COUNT }
    );
    GraphicsPipelineDesc model;
    model.m_DebugName = "pbr graph";
    model.m_VertexShader = viewer.m_ModelVertexShader;
    model.m_FragmentShader = viewer.m_GraphFragmentShader;
    FillModelVertexLayout(model);
    viewer.m_GraphPipeline = CreateGraphicsPipeline(device, model);
    model.m_IsBackFaceCullingEnabled = false;
    viewer.m_GraphPipelineBothSides = CreateGraphicsPipeline(device, model);
    if (core::IsInvalidHandle(viewer.m_GraphPipeline) || core::IsInvalidHandle(viewer.m_GraphPipelineBothSides))
    {
        viewer.m_GraphState = MaterialProgramState::FAILED;
        viewer.m_GraphError = "pipeline creation failed";
        return viewer.m_GraphState;
    }
    viewer.m_GraphParameters = viewer.m_GraphPendingParameters;
    viewer.m_GraphBlobHash = result.m_Hash;
    viewer.m_GraphState = MaterialProgramState::READY;
    return viewer.m_GraphState;
}

LightHandle ViewerAddLight(ModelViewer& viewer, const LightRecord& light)
{
    return AddLight(viewer.m_Lights, light);
}

bool ViewerRemoveLight(ModelViewer& viewer, LightHandle handle)
{
    std::erase(viewer.m_ModelLights, handle);
    return RemoveLight(viewer.m_Lights, handle);
}

void ViewerClearLights(ModelViewer& viewer)
{
    ClearLights(viewer.m_Lights);
    viewer.m_ModelLights.clear();
}

void ViewerSetModelLightsEnabled(ModelViewer& viewer, bool isEnabled)
{
    for (const LightHandle handle : viewer.m_ModelLights)
    {
        if (LightRecord* light = FindLight(viewer.m_Lights, handle))
        {
            light->m_IsEnabled = isEnabled;
        }
    }
}

bool ViewerSetShadowSettings(ModelViewer& viewer, const ShadowSettings& settings)
{
    ShadowSettings clamped = settings;
    clamped.m_PcfRadius = std::min(clamped.m_PcfRadius, MAX_SHADOW_PCF_RADIUS);
    clamped.m_Resolution = std::clamp(clamped.m_Resolution, 64u, 8192u);
    if (clamped.m_Resolution != viewer.m_Shadow.m_Resolution)
    {
        Device& device = *viewer.m_Device;
        const TextureHandle resized = CreateTexture
        (
            device,
            { .m_DebugName = "ViewerShadowMap",
              .m_Width = clamped.m_Resolution,
              .m_Height = clamped.m_Resolution,
              .m_Format = TextureFormat::D32F,
              .m_IsSampledDepth = true }
        );
        if (core::IsInvalidHandle(resized))
        {
            return false;
        }
        DestroyTexture(device, viewer.m_ShadowMap);
        viewer.m_ShadowMap = resized;
    }
    viewer.m_Shadow = clamped;
    return true;
}

MaterialProgramState ViewerWaitGraphMaterial(ModelViewer& viewer)
{
    if (viewer.m_GraphService != nullptr)
    {
        material::WaitIdle(*viewer.m_GraphService);
    }
    return ViewerPollGraphMaterial(viewer);
}

bool ViewerRender(ModelViewer& viewer, const ViewerCamera& view, std::vector<u8>* pixels)
{
    PROFILE_ZONE("render::ViewerRender");
    Device& device = *viewer.m_Device;
    if (viewer.m_Draws.empty() || core::IsInvalidHandle(viewer.m_SpecularCube))
    {
        return false;
    }
    // Orbit camera: looks at the centre of the model's bounding sphere from a distance that fits it.
    const f32 radius = std::fmax(viewer.m_BoundingSphere.m_Radius, 1e-3f);
    const f32 distance = radius / std::sin(view.m_FieldOfView * 0.5f) * FIT_MARGIN * view.m_DistanceScale;
    const core::Vec3 orbitCenter = viewer.m_BoundingSphere.m_Center;
    const core::Vec3 eye = orbitCenter + core::Vec3{ std::cos(view.m_Pitch) * std::sin(view.m_Yaw),
                                                     std::sin(view.m_Pitch),
                                                     std::cos(view.m_Pitch) * std::cos(view.m_Yaw) } *
                                             distance;
    const f32 aspect = static_cast<f32>(viewer.m_Width) / static_cast<f32>(viewer.m_Height);
    const core::Mat4 viewProjection = Multiply
    (
        core::Perspective
        (
            view.m_FieldOfView,
            aspect,
            std::fmax(distance - radius * 2.0f, radius * 0.05f),
            distance + radius * 4.0f
        ),
        LookAt(eye, orbitCenter, { 0.0f, 1.0f, 0.0f })
    );
    ViewConstantsVertex viewConstants = {};
    viewConstants.m_ViewProjection = viewProjection;
    viewConstants.m_InverseViewProjection = Invert(viewProjection);
    FrameConstantsFragment frameConstants = {};
    frameConstants.m_CameraPosition[0] = eye.m_X;
    frameConstants.m_CameraPosition[1] = eye.m_Y;
    frameConstants.m_CameraPosition[2] = eye.m_Z;
    std::memcpy(frameConstants.m_Sh, viewer.m_ShIrradiance, sizeof frameConstants.m_Sh);
    frameConstants.m_ExposureAndSpecularMip[0] = view.m_Exposure;
    frameConstants.m_ExposureAndSpecularMip[1] = static_cast<f32>(viewer.m_SpecularMipCount - 1);
    // Direct lights and the shadow map of the first shadow-casting directional light.
    ShaderLights lights;
    PackLights(viewer.m_Lights, lights);
    std::memcpy(frameConstants.m_Lights, lights.m_Lights, sizeof frameConstants.m_Lights);
    frameConstants.m_LightInfo[0] = static_cast<f32>(lights.m_Count);
    frameConstants.m_LightInfo[1] = static_cast<f32>(viewer.m_Shadow.m_PcfRadius);
    ShadowFit shadowFit;
    if (viewer.m_Shadow.m_IsEnabled)
    {
        if (const LightRecord* caster = FindLight(viewer.m_Lights, lights.m_ShadowCaster))
        {
            shadowFit = FitDirectionalShadow(caster->m_Direction, viewer.m_BoundingSphere, viewer.m_Shadow.m_Resolution);
        }
    }
    const bool hasShadow = shadowFit.m_Resolution != 0;
    if (hasShadow)
    {
        frameConstants.m_ShadowViewProjection = shadowFit.m_ViewProjection;
        frameConstants.m_ShadowParameters[0] =
            viewer.m_Shadow.m_DepthBiasTexels * shadowFit.m_WorldUnitsPerTexel / shadowFit.m_DepthRange;
        frameConstants.m_ShadowParameters[1] = viewer.m_Shadow.m_NormalBiasTexels * shadowFit.m_WorldUnitsPerTexel;
        frameConstants.m_ShadowParameters[2] = 1.0f / static_cast<f32>(shadowFit.m_Resolution);
        frameConstants.m_ShadowParameters[3] = 1.0f;
    }

    ViewerPollGraphMaterial(viewer);
    const bool usesGraphMaterial = viewer.m_UsesGraphMaterial && !core::IsInvalidHandle(viewer.m_GraphPipeline);
    if (!BeginFrame(device))
    {
        return false;
    }
    FrameGraph& graph = viewer.m_FrameGraph;
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture
    (
        graph,
        { .m_DebugName = "ViewerColor",
          .m_Width = viewer.m_Width,
          .m_Height = viewer.m_Height,
          .m_Format = FrameGraphTextureFormat::RGBA8 },
        false,
        PackTextureHandle(viewer.m_ColorTarget)
    );
    MarkOutput(graph, target);
    FrameGraphTexture shadowTexture;
    if (hasShadow)
    {
        shadowTexture = ImportTexture
        (
            graph,
            { .m_DebugName = "ViewerShadowMap",
              .m_Width = shadowFit.m_Resolution,
              .m_Height = shadowFit.m_Resolution,
              .m_Format = FrameGraphTextureFormat::D32F },
            false,
            PackTextureHandle(viewer.m_ShadowMap)
        );
        AddPass
        (
            graph,
            "Shadow",
            [&](FrameGraphPassBuilder& builder)
            {
                FrameGraphAttachmentDesc depthDecl = { .m_HasClear = true };
                depthDecl.m_ClearValue.m_Value[0] = 1.0f;
                WriteDepthAttachment(builder, shadowTexture, depthDecl);
            },
            [&](const FrameGraphPassContext& context)
            {
                SDL_GPURenderPass* pass = static_cast<SDL_GPURenderPass*>(context.m_NativeRenderPass);
                const SDL_GPUBufferBinding vertexBindings[3] = { { .buffer = GetNative(device, viewer.m_Vertices), .offset = 0 },
                                                                 { .buffer = GetNative(device, viewer.m_SecondUvs), .offset = 0 },
                                                         { .buffer = GetNative(device, viewer.m_TangentStream), .offset = 0 } };
                const SDL_GPUBufferBinding indexBinding = { .buffer = GetNative(device, viewer.m_Indices), .offset = 0 };
                SDL_BindGPUVertexBuffers(pass, 0, vertexBindings, 3);
                SDL_BindGPUIndexBuffer(pass, &indexBinding, SDL_GPU_INDEXELEMENTSIZE_32BIT);
                ViewConstantsVertex shadowView = {};
                shadowView.m_ViewProjection = shadowFit.m_ViewProjection;
                bool isMaskPipelineBound = false;
                bool isAnyPipelineBound = false;
                for (const ViewerDraw& draw : viewer.m_Draws)
                {
                    if (!draw.m_IsVisible)
                    {
                        continue;
                    }
                    const ViewerMaterial& material = viewer.m_Materials[draw.m_Material];
                    if (material.m_AlphaMode == AlphaMode::BLEND)
                    {
                        continue;  // blended surfaces cast no shadow: the map only knows opaque and alpha-tested geometry
                    }
                    const bool isMasked = material.m_AlphaMode == AlphaMode::MASK;
                    if (!isAnyPipelineBound || isMasked != isMaskPipelineBound)
                    {
                        SDL_BindGPUGraphicsPipeline(pass, GetNative(device, isMasked ? viewer.m_ShadowMaskPipeline : viewer.m_ShadowPipeline));
                        isMaskPipelineBound = isMasked;
                        isAnyPipelineBound = true;
                    }
                    std::memcpy(shadowView.m_WorldRows, draw.m_WorldFromLocal.m_Values, sizeof shadowView.m_WorldRows);
                    SDL_PushGPUVertexUniformData(device.m_CommandBuffer, VERTEX_UNIFORM_SLOT_VIEW, &shadowView, sizeof shadowView);
                    if (isMasked)
                    {
                        // The alpha test reads the material's base colour texture, alpha factor and cutoff (slot 0 is unused here).
                        SDL_PushGPUFragmentUniformData(device.m_CommandBuffer, FRAGMENT_UNIFORM_SLOT_FRAME, &frameConstants, sizeof frameConstants);
                        SDL_PushGPUFragmentUniformData(device.m_CommandBuffer, FRAGMENT_UNIFORM_SLOT_MATERIAL, &material.m_Constants, sizeof material.m_Constants);
                        const TextureResource* base = core::FindHandlePoolItem(device.m_Textures, material.m_Textures[PBR_SLOT_BASE_COLOR]);
                        const SDL_GPUTextureSamplerBinding binding = { .texture = base->m_Native,
                                                                       .sampler = viewer.m_Samplers[material.m_Samplers[PBR_SLOT_BASE_COLOR]] };
                        SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);
                    }
                    SDL_DrawGPUIndexedPrimitives(pass, draw.m_IndexCount, 1, draw.m_FirstIndex, draw.m_BaseVertex, 0);
                }
            }
        );
    }

    // Opaque and alpha-masked draws in model order; alpha-blended draws sorted back to front by the distance from the eye to the
    // centre of each instance's bounding sphere (nearest last, so it blends over the farther ones). A graph material replaces
    // every model material and is opaque, so with one all draws are in the first list.
    std::vector<u32> opaqueDraws;
    std::vector<u32> blendDraws;
    for (u32 i = 0; i < viewer.m_Draws.size(); ++i)
    {
        if (!viewer.m_Draws[i].m_IsVisible)
        {
            continue;
        }
        const bool isBlended = !usesGraphMaterial && viewer.m_Materials[viewer.m_Draws[i].m_Material].m_AlphaMode == AlphaMode::BLEND;
        (isBlended ? blendDraws : opaqueDraws).push_back(i);
    }
    std::vector<core::Vec3> drawCenters(viewer.m_Draws.size());
    for (size_t i = 0; i < viewer.m_Draws.size(); ++i)
    {
        drawCenters[i] = viewer.m_Draws[i].m_WorldCenter;
    }
    SortBackToFront(blendDraws, drawCenters, eye);

    // Pixels one world unit covers at distance 1, for the level of detail choice.
    const f32 lodPixelsPerWorldUnit = static_cast<f32>(viewer.m_Height) / (2.0f * std::tan(view.m_FieldOfView * 0.5f));

    // Records the draws of `order`: model materials (constants, 13 textures with their own samplers) or the graph material.
    const auto recordDraws = [&](SDL_GPURenderPass* pass, const std::vector<u32>& order, bool isBlendPass)
    {
        const SDL_GPUBufferBinding vertexBindings[3] = { { .buffer = GetNative(device, viewer.m_Vertices), .offset = 0 },
                                                         { .buffer = GetNative(device, viewer.m_SecondUvs), .offset = 0 },
                                                         { .buffer = GetNative(device, viewer.m_TangentStream), .offset = 0 } };
        const SDL_GPUBufferBinding indexBinding = { .buffer = GetNative(device, viewer.m_Indices), .offset = 0 };
        SDL_BindGPUVertexBuffers(pass, 0, vertexBindings, 3);
        SDL_BindGPUIndexBuffer(pass, &indexBinding, SDL_GPU_INDEXELEMENTSIZE_32BIT);
        const TextureResource* specular = core::FindHandlePoolItem(device.m_Textures, viewer.m_SpecularCube);
        const TextureResource* brdf = core::FindHandlePoolItem(device.m_Textures, viewer.m_BrdfLut);
        const TextureResource* shadow = core::FindHandlePoolItem(device.m_Textures, viewer.m_ShadowMap);
        const auto fillEnvironment = [&](SDL_GPUTextureSamplerBinding* bindings)
        {
            bindings[SAMPLER_SLOT_SPECULAR] = { .texture = specular->m_Native, .sampler = specular->m_Sampler };
            bindings[SAMPLER_SLOT_BRDF] = { .texture = brdf->m_Native, .sampler = brdf->m_Sampler };
            bindings[SAMPLER_SLOT_SHADOW] = { .texture = shadow->m_Native, .sampler = shadow->m_Sampler };
        };
        // With a ready graph material every draw uses its pipelines (frame constants in fragment slot 1, its parameter block
        // in slot 0, material textures in samplers 0..3); otherwise the model's own materials and pipelines.
        const bool graphDraw = usesGraphMaterial;
        const GraphicsPipelineHandle singleSided =
            graphDraw ? viewer.m_GraphPipeline : (isBlendPass ? viewer.m_BlendPipeline : viewer.m_ModelPipeline);
        const GraphicsPipelineHandle doubleSided =
            graphDraw ? viewer.m_GraphPipelineBothSides
                      : (isBlendPass ? viewer.m_BlendPipelineDoubleSided : viewer.m_ModelPipelineDoubleSided);
        const u32 frameSlot = graphDraw ? GRAPH_UNIFORM_SLOT_FRAME : FRAGMENT_UNIFORM_SLOT_FRAME;
        bool bothSides = false;
        bool pipelineChanged = true;
        SDL_BindGPUGraphicsPipeline(pass, GetNative(device, singleSided));
        for (const u32 drawIndex : order)
        {
            const ViewerDraw& draw = viewer.m_Draws[drawIndex];
            const ViewerMaterial& material = viewer.m_Materials[draw.m_Material];
            // Level of detail: the coarsest simplified level whose error stays under LOD_MAX_ERROR_PIXELS at this distance.
            u32 drawFirstIndex = draw.m_FirstIndex;
            u32 drawIndexCount = draw.m_IndexCount;
            if (viewer.m_UsesLods && draw.m_LodCount > 0)
            {
                const u32 level = SelectLodByErrors(viewer.m_LodErrors.data() + draw.m_FirstLod, draw.m_LodCount, draw.m_WorldScale, Length(draw.m_WorldCenter - eye), lodPixelsPerWorldUnit);
                if (level > 0)
                {
                    const ViewerLodRange& range = viewer.m_LodRanges[draw.m_FirstLod + level - 1];
                    drawFirstIndex = range.m_FirstIndex;
                    drawIndexCount = range.m_IndexCount;
                }
            }
            if (!graphDraw && material.m_IsDoubleSided != bothSides)
            {
                bothSides = material.m_IsDoubleSided;
                SDL_BindGPUGraphicsPipeline(pass, GetNative(device, bothSides ? doubleSided : singleSided));
                pipelineChanged = true;
            }
            if (pipelineChanged)
            {
                SDL_PushGPUFragmentUniformData(device.m_CommandBuffer, frameSlot, &frameConstants, sizeof frameConstants);
                if (graphDraw)
                {
                    SDL_PushGPUFragmentUniformData
                    (
                        device.m_CommandBuffer,
                        0,
                        viewer.m_GraphParameters.data(),
                        static_cast<u32>(viewer.m_GraphParameters.size() * sizeof(f32))
                    );
                }
                pipelineChanged = false;
            }
            std::memcpy(viewConstants.m_WorldRows, draw.m_WorldFromLocal.m_Values, sizeof viewConstants.m_WorldRows);
            std::memcpy(viewConstants.m_NormalRows, draw.m_NormalRows, sizeof viewConstants.m_NormalRows);
            SDL_PushGPUVertexUniformData(device.m_CommandBuffer, VERTEX_UNIFORM_SLOT_VIEW, &viewConstants, sizeof viewConstants);
            SDL_GPUTextureSamplerBinding bindings[PBR_MODEL_SAMPLER_COUNT];
            if (graphDraw)
            {
                const TextureResource* white = core::FindHandlePoolItem(device.m_Textures, viewer.m_DefaultWhite);
                for (u32 slot = 0; slot < 5; ++slot)
                {
                    const TextureResource* texture = slot < MATERIAL_TEXTURE_SLOT_COUNT
                                                         ? core::FindHandlePoolItem(device.m_Textures, viewer.m_GraphTextures[slot])
                                                         : nullptr;
                    texture = texture != nullptr ? texture : white;
                    bindings[slot] = { .texture = texture->m_Native, .sampler = texture->m_Sampler };
                }
                fillEnvironment(bindings);
                SDL_BindGPUFragmentSamplers(pass, 0, bindings, VIEWER_TEXTURE_SLOT_COUNT);
                SDL_DrawGPUIndexedPrimitives(pass, drawIndexCount, 1, drawFirstIndex, draw.m_BaseVertex, 0);
                continue;
            }
            SDL_PushGPUFragmentUniformData(device.m_CommandBuffer, FRAGMENT_UNIFORM_SLOT_MATERIAL, &material.m_Constants, sizeof material.m_Constants);
            for (u32 slot = 0; slot < PBR_TEXTURE_SLOT_COUNT; ++slot)
            {
                const TextureResource* texture = core::FindHandlePoolItem(device.m_Textures, material.m_Textures[slot]);
                bindings[PbrRegisterOfSlot(slot)] = { .texture = texture->m_Native, .sampler = viewer.m_Samplers[material.m_Samplers[slot]] };
            }
            fillEnvironment(bindings);
            SDL_BindGPUFragmentSamplers(pass, 0, bindings, PBR_MODEL_SAMPLER_COUNT);
            SDL_DrawGPUIndexedPrimitives(pass, drawIndexCount, 1, drawFirstIndex, draw.m_BaseVertex, 0);
        }
    };

    FrameGraphTexture viewerDepth;  // created by the Viewer pass, loaded and tested (not written) by the Transparent pass
    AddPass
    (
        graph,
        "Viewer",
        [&](FrameGraphPassBuilder& builder)
        {
            if (hasShadow)
            {
                SampleTexture(builder, shadowTexture);
            }
            FrameGraphAttachmentDesc colorDecl = { .m_HasClear = true };
            for (u32 c = 0; c < 4; ++c)
            {
                colorDecl.m_ClearValue.m_Value[c] = VIEWER_CLEAR_COLOR[c];
            }
            WriteColorAttachment(builder, target, colorDecl);
            viewerDepth = CreateTransientTexture
            (
                builder,
                { .m_DebugName = "ViewerDepth",
                  .m_Width = viewer.m_Width,
                  .m_Height = viewer.m_Height,
                  .m_Format = FrameGraphTextureFormat::D32F }
            );
            FrameGraphAttachmentDesc depthDecl = { .m_HasClear = true };
            depthDecl.m_ClearValue.m_Value[0] = 1.0f;
            WriteDepthAttachment(builder, viewerDepth, depthDecl);
        },
        [&](const FrameGraphPassContext& context)
        {
            SDL_GPURenderPass* pass = static_cast<SDL_GPURenderPass*>(context.m_NativeRenderPass);
            // 1. The environment as the background: one triangle over the whole target, no depth.
            {
                const TextureResource* specular = core::FindHandlePoolItem(device.m_Textures, viewer.m_SpecularCube);
                const TextureResource* brdf = core::FindHandlePoolItem(device.m_Textures, viewer.m_BrdfLut);
                const TextureResource* shadow = core::FindHandlePoolItem(device.m_Textures, viewer.m_ShadowMap);
                const TextureResource* white = core::FindHandlePoolItem(device.m_Textures, viewer.m_DefaultWhite);
                SDL_GPUTextureSamplerBinding bindings[VIEWER_TEXTURE_SLOT_COUNT];
                for (u32 slot = 0; slot < VIEWER_TEXTURE_SLOT_COUNT; ++slot)
                {
                    bindings[slot] = { .texture = white->m_Native, .sampler = white->m_Sampler };
                }
                bindings[SAMPLER_SLOT_SPECULAR] = { .texture = specular->m_Native, .sampler = specular->m_Sampler };
                bindings[SAMPLER_SLOT_BRDF] = { .texture = brdf->m_Native, .sampler = brdf->m_Sampler };
                bindings[SAMPLER_SLOT_SHADOW] = { .texture = shadow->m_Native, .sampler = shadow->m_Sampler };
                SDL_BindGPUGraphicsPipeline(pass, GetNative(device, viewer.m_BackgroundPipeline));
                // Uniforms are pushed after the pipeline they belong to is bound (SDL checks the slots against the pipeline).
                SDL_PushGPUVertexUniformData(device.m_CommandBuffer, VERTEX_UNIFORM_SLOT_VIEW, &viewConstants, sizeof viewConstants);
                SDL_PushGPUFragmentUniformData(device.m_CommandBuffer, FRAGMENT_UNIFORM_SLOT_FRAME, &frameConstants, sizeof frameConstants);
                SDL_BindGPUFragmentSamplers(pass, 0, bindings, VIEWER_TEXTURE_SLOT_COUNT);
                SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
            }
            // 2. The opaque and alpha-masked instances: one indexed draw per instance.
            recordDraws(pass, opaqueDraws, false);
        }
    );
    if (!blendDraws.empty())
    {
        // The transparent pass: same colour and depth attachments, loaded; it only reads the depth the opaque pass wrote
        // (the blend pipelines have depth writes off). The compiler merges it into the Viewer render pass.
        AddPass
        (
            graph,
            "Transparent",
            [&](FrameGraphPassBuilder& builder)
            {
                if (hasShadow)
                {
                    SampleTexture(builder, shadowTexture);
                }
                WriteColorAttachment(builder, target, { .m_KeepsContents = true });
                WriteDepthAttachment(builder, viewerDepth, { .m_KeepsContents = true });
            },
            [&](const FrameGraphPassContext& context)
            {
                recordDraws(static_cast<SDL_GPURenderPass*>(context.m_NativeRenderPass), blendDraws, true);
            }
        );
    }
    if (pixels != nullptr)
    {
        AddPass
        (
            graph,
            "Readback",
            [&](FrameGraphPassBuilder& builder)
            {
                ReadbackTexture(builder, target);
            },
            [](const FrameGraphPassContext&)
            {
            }
        );
    }
    FrameGraphExecuteResult executed;
    if (CompileFrameGraph(graph, viewer.m_FrameGraphPool))
    {
        executed = ExecuteFrameGraph(graph, viewer.m_FrameGraphPool, viewer.m_FrameGraphGpuPool, device);
        TrimGpuPool(viewer.m_FrameGraphPool, viewer.m_FrameGraphGpuPool, device);
    }
    else
    {
        CORE_LOG_ERROR("render: viewer frame graph invalid: %s", DescribeFrameGraph(graph).c_str());
    }
    return EndFrame(device, executed.m_ReadbackTexture, pixels) && executed.m_Ok;
}
}  // namespace render
