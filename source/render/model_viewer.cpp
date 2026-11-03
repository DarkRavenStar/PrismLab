// source/render/model_viewer.cpp
// The PBR model viewer: uploads, camera, one frame graph pass; see model_viewer.h.
#include "model_viewer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>
#include <core/Log.h>
#include <profile/Profile.h>

namespace render
{
namespace
{
constexpr f32 PIPELINE_CLEAR_COLOR[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
constexpr f32 FIT_MARGIN = 1.08f;  // how much room the model gets around its bounding sphere
constexpr u32 MODEL_UNIFORM_SLOT_VIEW = 0;
constexpr u32 FRAGMENT_UNIFORM_SLOT_FRAME = 0;
constexpr u32 FRAGMENT_UNIFORM_SLOT_MATERIAL = 1;
constexpr u32 GRAPH_UNIFORM_SLOT_FRAME = 1;  // the generated material's parameter block owns slot 0
constexpr u32 SAMPLER_SLOT_SPECULAR = 5;
constexpr u32 SAMPLER_SLOT_BRDF = 6;

// Layouts of the constant buffers in pbr.hlsl.
struct ViewConstantsVertex
{
    Mat4 m_ViewProj;
    Mat4 m_InverseViewProj;
    f32 m_WorldRows[12];
    f32 m_NormalRows[12];
};
static_assert(sizeof(ViewConstantsVertex) == 224);

struct FrameConstantsFragment
{
    f32 m_CameraPosition[4];
    f32 m_Sh[SH_COEFFICIENTS][4];
    f32 m_Settings[4];
};
static_assert(sizeof(FrameConstantsFragment) == 176);

struct MaterialConstants
{
    f32 m_BaseColor[4];
    f32 m_MetalRoughNormalOcclusion[4];
    f32 m_EmissiveCutoff[4];
};
static_assert(sizeof(MaterialConstants) == 48);

bool ReadBlob(const char* directory, const char* entry, const char* extension, std::vector<u8>& out)
{
    char path[512];
    std::snprintf(path, sizeof path, "%s/pbr.%s.%s", directory, entry, extension);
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
          .m_Entry = entry,
          .m_Spirv = spirv.data(),
          .m_SpirvSize = static_cast<u32>(spirv.size()),
          .m_Dxil = dxil.data(),
          .m_DxilSize = static_cast<u32>(dxil.size()),
          .m_UniformBuffers = uniforms,
          .m_Samplers = samplers }
    );
}

// Inverse of a general 4x4 matrix (row-major) by cofactors; the identity when singular.
Mat4 Invert(const Mat4& m)
{
    const f32* a = m.m_V;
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
    Mat4 out;
    if (std::fabs(determinant) < 1e-20f)
    {
        return out;
    }
    for (u32 i = 0; i < 16; ++i)
    {
        out.m_V[i] = inverse[i] / determinant;
    }
    return out;
}

// Rows of the cofactor matrix of the linear part of `world`: the inverse transpose up to the determinant, which the shader
// removes by normalising. The fourth column is 0.
void NormalRowsOf(const Affine& world, f32 (&rows)[12])
{
    const Vec3 r0 = { world.m_V[0], world.m_V[1], world.m_V[2] };
    const Vec3 r1 = { world.m_V[4], world.m_V[5], world.m_V[6] };
    const Vec3 r2 = { world.m_V[8], world.m_V[9], world.m_V[10] };
    const Vec3 c0 = Cross(r1, r2);
    const Vec3 c1 = Cross(r2, r0);
    const Vec3 c2 = Cross(r0, r1);
    const Vec3 cofactors[3] = { c0, c1, c2 };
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
        { .m_DebugName = name, .m_Width = 1, .m_Height = 1, .m_Format = TextureFormat::RGBA8, .m_SampledOnly = true }
    );
}

// A model image with a full mip chain (box filter on the CPU), uploaded level by level.
TextureHandle UploadImage(ModelViewer& viewer, const ModelImage& image)
{
    u32 levels = 1;
    for (u32 size = std::max(image.m_Width, image.m_Height); size > 1; size >>= 1)
    {
        ++levels;
    }
    const TextureHandle texture = CreateTexture
    (
        *viewer.m_Device,
        { .m_DebugName = "ModelImage",
          .m_Width = image.m_Width,
          .m_Height = image.m_Height,
          .m_Format = image.m_IsSrgb ? TextureFormat::RGBA8_SRGB : TextureFormat::RGBA8,
          .m_MipLevels = levels,
          .m_SampledOnly = true }
    );
    if (core::IsInvalidHandle(texture))
    {
        return texture;
    }
    std::vector<u8> current = image.m_Rgba;
    u32 width = image.m_Width;
    u32 height = image.m_Height;
    for (u32 level = 0; level < levels; ++level)
    {
        UploadToTextureLevel(*viewer.m_Device, texture, current.data(), width * height * 4, width, height, level, 0);
        const u32 nextWidth = std::max(1u, width / 2);
        const u32 nextHeight = std::max(1u, height / 2);
        std::vector<u8> next(static_cast<size_t>(nextWidth) * nextHeight * 4);
        for (u32 y = 0; y < nextHeight; ++y)
        {
            for (u32 x = 0; x < nextWidth; ++x)
            {
                for (u32 c = 0; c < 4; ++c)
                {
                    u32 sum = 0;
                    for (u32 dy = 0; dy < 2; ++dy)
                    {
                        for (u32 dx = 0; dx < 2; ++dx)
                        {
                            const u32 sx = std::min(x * 2 + dx, width - 1);
                            const u32 sy = std::min(y * 2 + dy, height - 1);
                            sum += current[(static_cast<size_t>(sy) * width + sx) * 4 + c];
                        }
                    }
                    next[(static_cast<size_t>(y) * nextWidth + x) * 4 + c] = static_cast<u8>((sum + 2) / 4);
                }
            }
        }
        current.swap(next);
        width = nextWidth;
        height = nextHeight;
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
    viewer.m_Vertices = {};
    viewer.m_Indices = {};
    viewer.m_Draws.clear();
    viewer.m_Materials.clear();
}
}  // namespace

bool CreateModelViewer(ModelViewer& viewer, Device& device, u32 width, u32 height, const char* shaderDirectory)
{
    viewer = ModelViewer{};
    viewer.m_Device = &device;
    viewer.m_Width = width;
    viewer.m_ShaderDirectory = shaderDirectory;
    viewer.m_Height = height;
    viewer.m_ModelVertex = LoadShader(device, shaderDirectory, "VSModel", ShaderStage::VERTEX, 1, 0);
    viewer.m_ModelFragment =
        LoadShader(device, shaderDirectory, "PSModel", ShaderStage::FRAGMENT, 2, VIEWER_TEXTURE_SLOTS);
    viewer.m_BackgroundVertex = LoadShader(device, shaderDirectory, "VSBackground", ShaderStage::VERTEX, 1, 0);
    viewer.m_BackgroundFragment =
        LoadShader(device, shaderDirectory, "PSBackground", ShaderStage::FRAGMENT, 1, VIEWER_TEXTURE_SLOTS);
    viewer.m_Color = CreateTexture
    (
        device,
        { .m_DebugName = "ViewerColor", .m_Width = width, .m_Height = height, .m_Format = TextureFormat::RGBA8 }
    );
    PipelineDesc model;
    model.m_DebugName = "pbr model";
    model.m_Vertex = viewer.m_ModelVertex;
    model.m_Fragment = viewer.m_ModelFragment;
    model.m_Slots[0] = { .m_Pitch = sizeof(Vertex), .m_PerInstance = false };
    model.m_SlotCount = 1;
    model.m_Attributes[0] = { .m_Location = 0,
                              .m_Slot = 0,
                              .m_Format = VertexFormat::FLOAT3,
                              .m_Offset = offsetof(Vertex, m_Position) };
    model.m_Attributes[1] = { .m_Location = 1,
                              .m_Slot = 0,
                              .m_Format = VertexFormat::FLOAT3,
                              .m_Offset = offsetof(Vertex, m_Normal) };
    model.m_Attributes[2] = { .m_Location = 2,
                              .m_Slot = 0,
                              .m_Format = VertexFormat::FLOAT2,
                              .m_Offset = offsetof(Vertex, m_Uv) };
    model.m_AttributeCount = 3;
    viewer.m_ModelPipeline = CreatePipeline(device, model);
    model.m_DebugName = "pbr model double sided";
    model.m_CullBack = false;
    viewer.m_ModelPipelineBothSides = CreatePipeline(device, model);
    PipelineDesc background;
    background.m_DebugName = "pbr background";
    background.m_Vertex = viewer.m_BackgroundVertex;
    background.m_Fragment = viewer.m_BackgroundFragment;
    background.m_DepthTest = false;
    background.m_DepthWrite = false;
    background.m_CullBack = false;
    viewer.m_BackgroundPipeline = CreatePipeline(device, background);
    viewer.m_DefaultWhite = CreateSolidTexture(viewer, "ViewerWhite");
    viewer.m_DefaultNormal = CreateSolidTexture(viewer, "ViewerFlatNormal");
    // The default textures are uploaded in a short frame of their own.
    const bool ok = !core::IsInvalidHandle(viewer.m_ModelVertex) && !core::IsInvalidHandle(viewer.m_ModelFragment) &&
                    !core::IsInvalidHandle(viewer.m_BackgroundVertex) &&
                    !core::IsInvalidHandle(viewer.m_BackgroundFragment) && !core::IsInvalidHandle(viewer.m_ModelPipeline) &&
                    !core::IsInvalidHandle(viewer.m_ModelPipelineBothSides) &&
                    !core::IsInvalidHandle(viewer.m_BackgroundPipeline) && !core::IsInvalidHandle(viewer.m_Color);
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
        DestroyTexture(device, viewer.m_BrdfTable);
        DestroyTexture(device, viewer.m_DefaultWhite);
        DestroyTexture(device, viewer.m_DefaultNormal);
        DestroyTexture(device, viewer.m_Color);
        DestroyPipeline(device, viewer.m_ModelPipeline);
        DestroyPipeline(device, viewer.m_ModelPipelineBothSides);
        DestroyPipeline(device, viewer.m_GraphPipeline);
        DestroyPipeline(device, viewer.m_GraphPipelineBothSides);
        DestroyShader(device, viewer.m_GraphPixel);
        for (const TextureHandle texture : viewer.m_GraphTextures)
        {
            DestroyTexture(device, texture);
        }
        DestroyPipeline(device, viewer.m_BackgroundPipeline);
        DestroyShader(device, viewer.m_ModelVertex);
        DestroyShader(device, viewer.m_ModelFragment);
        DestroyShader(device, viewer.m_BackgroundVertex);
        DestroyShader(device, viewer.m_BackgroundFragment);
        FgDestroyGpuPool(viewer.m_FgGpu, device);
    }
    viewer = ModelViewer{};
}

bool ViewerSetModel(ModelViewer& viewer, const ModelAsset& model)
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
    std::vector<u32> indices;
    std::vector<ViewerDraw> primitiveSlices(model.m_Primitives.size());
    for (size_t p = 0; p < model.m_Primitives.size(); ++p)
    {
        const MeshData& mesh = model.m_Primitives[p].m_Mesh;
        primitiveSlices[p].m_VertexOffset = static_cast<i32>(vertices.size());
        primitiveSlices[p].m_FirstIndex = static_cast<u32>(indices.size());
        primitiveSlices[p].m_IndexCount = static_cast<u32>(mesh.m_Indices.size());
        vertices.insert(vertices.end(), mesh.m_Vertices.begin(), mesh.m_Vertices.end());
        indices.insert(indices.end(), mesh.m_Indices.begin(), mesh.m_Indices.end());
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
    if (!BeginFrame(device))
    {
        return false;
    }
    UploadToBuffer(device, viewer.m_Vertices, 0, vertices.data(), static_cast<u32>(vertices.size() * sizeof(Vertex)));
    UploadToBuffer(device, viewer.m_Indices, 0, indices.data(), static_cast<u32>(indices.size() * sizeof(u32)));
    // The default textures are uploaded again here (cheap) so they are on the GPU before the first draw.
    const u8 white[4] = { 255, 255, 255, 255 };
    const u8 flat[4] = { 128, 128, 255, 255 };
    UploadToTexture(device, viewer.m_DefaultWhite, white, 1, 1);
    UploadToTexture(device, viewer.m_DefaultNormal, flat, 1, 1);
    std::vector<TextureHandle> imageTextures(model.m_Images.size());
    for (size_t i = 0; i < model.m_Images.size(); ++i)
    {
        const ModelImage& image = model.m_Images[i];
        if (!image.m_Rgba.empty())
        {
            imageTextures[i] = UploadImage(viewer, image);
            viewer.m_ModelTextures.push_back(imageTextures[i]);
        }
    }
    const auto textureOrDefault = [&](u32 imageIndex, TextureHandle fallback)
    {
        return (imageIndex != NO_INDEX && imageIndex < imageTextures.size() &&
                !core::IsInvalidHandle(imageTextures[imageIndex]))
                   ? imageTextures[imageIndex]
                   : fallback;
    };
    viewer.m_Materials.reserve(model.m_Materials.size() + 1);
    for (const ModelMaterial& source : model.m_Materials)
    {
        ViewerMaterial material;
        std::memcpy(material.m_BaseColor, source.m_BaseColor, sizeof material.m_BaseColor);
        material.m_MetalRoughNormalOcclusion[0] = source.m_Metallic;
        material.m_MetalRoughNormalOcclusion[1] = source.m_Roughness;
        material.m_MetalRoughNormalOcclusion[2] = source.m_NormalScale;
        material.m_MetalRoughNormalOcclusion[3] = source.m_OcclusionStrength;
        std::memcpy(material.m_EmissiveCutoff, source.m_Emissive, 3 * sizeof(f32));
        // Only MASK discards; BLEND is drawn opaque in this version (no blending state in the device wrapper yet).
        material.m_EmissiveCutoff[3] = source.m_Alpha == AlphaMode::MASK ? source.m_AlphaCutoff : -1.0f;
        material.m_Textures[0] = textureOrDefault(source.m_BaseColorImage, viewer.m_DefaultWhite);
        material.m_Textures[1] = textureOrDefault(source.m_MetallicRoughnessImage, viewer.m_DefaultWhite);
        material.m_Textures[2] = textureOrDefault(source.m_NormalImage, viewer.m_DefaultNormal);
        material.m_Textures[3] = textureOrDefault(source.m_OcclusionImage, viewer.m_DefaultWhite);
        material.m_Textures[4] = textureOrDefault(source.m_EmissiveImage, viewer.m_DefaultWhite);
        material.m_DoubleSided = source.m_DoubleSided;
        viewer.m_Materials.push_back(material);
    }
    // The material for primitives that name none: the glTF default (white, fully metallic and rough would be harsh; use a
    // neutral dielectric so a file without materials looks reasonable).
    ViewerMaterial fallback;
    fallback.m_BaseColor[0] = fallback.m_BaseColor[1] = fallback.m_BaseColor[2] = fallback.m_BaseColor[3] = 0.8f;
    fallback.m_BaseColor[3] = 1.0f;
    fallback.m_MetalRoughNormalOcclusion[0] = 0.0f;
    fallback.m_MetalRoughNormalOcclusion[1] = 0.5f;
    fallback.m_MetalRoughNormalOcclusion[2] = 1.0f;
    fallback.m_MetalRoughNormalOcclusion[3] = 1.0f;
    fallback.m_EmissiveCutoff[3] = -1.0f;
    for (u32 slot = 0; slot < 5; ++slot)
    {
        fallback.m_Textures[slot] = slot == 2 ? viewer.m_DefaultNormal : viewer.m_DefaultWhite;
    }
    const u32 fallbackIndex = static_cast<u32>(viewer.m_Materials.size());
    viewer.m_Materials.push_back(fallback);
    for (const ModelInstance& instance : model.m_Instances)
    {
        ViewerDraw draw = primitiveSlices[instance.m_Primitive];
        const u32 materialIndex =
            instance.m_Material != NO_INDEX ? instance.m_Material : model.m_Primitives[instance.m_Primitive].m_Material;
        draw.m_Material = materialIndex != NO_INDEX && materialIndex < fallbackIndex ? materialIndex : fallbackIndex;
        draw.m_World = instance.m_World;
        NormalRowsOf(instance.m_World, draw.m_NormalRows);
        viewer.m_Draws.push_back(draw);
    }
    viewer.m_Bounds = model.m_Bounds;
    return EndFrame(device, {}, nullptr);
}

bool ViewerSetEnvironment(ModelViewer& viewer, const IblData& ibl)
{
    PROFILE_ZONE("render::ViewerSetEnvironment");
    Device& device = *viewer.m_Device;
    DestroyTexture(device, viewer.m_SpecularCube);
    DestroyTexture(device, viewer.m_BrdfTable);
    viewer.m_SpecularCube = CreateTexture
    (
        device,
        { .m_DebugName = "EnvironmentSpecular",
          .m_Width = ibl.m_SpecularSize,
          .m_Height = ibl.m_SpecularSize,
          .m_Format = TextureFormat::RGBA16F,
          .m_Kind = TextureKind::CUBE,
          .m_MipLevels = ibl.m_SpecularMips,
          .m_SampledOnly = true }
    );
    viewer.m_BrdfTable = CreateTexture
    (
        device,
        { .m_DebugName = "BrdfTable",
          .m_Width = ibl.m_LutSize,
          .m_Height = ibl.m_LutSize,
          .m_Format = TextureFormat::RGBA16F,
          .m_SampledOnly = true }
    );
    if (core::IsInvalidHandle(viewer.m_SpecularCube) || core::IsInvalidHandle(viewer.m_BrdfTable) || !BeginFrame(device))
    {
        return false;
    }
    std::vector<u16> half;
    for (u32 mip = 0; mip < ibl.m_SpecularMips; ++mip)
    {
        const u32 size = SpecularMipSize(ibl, mip);
        const size_t faceFloats = static_cast<size_t>(size) * size * 4;
        half.resize(faceFloats);
        for (u32 face = 0; face < CUBE_FACES; ++face)
        {
            const f32* source = ibl.m_Specular.data() + SpecularMipOffset(ibl, mip) + faceFloats * face;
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
        viewer.m_BrdfTable,
        half.data(),
        static_cast<u32>(half.size() * 2),
        ibl.m_LutSize,
        ibl.m_LutSize,
        0,
        0
    );
    std::memcpy(viewer.m_Sh, ibl.m_Sh, sizeof viewer.m_Sh);
    viewer.m_SpecularMips = ibl.m_SpecularMips;
    return EndFrame(device, {}, nullptr);
}

namespace
{
// Appended to the generated material HLSL. Uses MaterialInputs / MaterialSurface / EvaluateMaterial from it and ShadePbr from
// pbr_lighting.hlsli; the varyings match VSModel of pbr.hlsl, which is the vertex shader of the graph pipeline too.
const char* const GRAPH_TAIL = R"(
// ---------------------------------------------------------------- model viewer wrapper (source/render/model_viewer.cpp)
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
    const float3 color = ShadePbr(s.base_color, saturate(s.base_metalness), clamp(s.specular_roughness, 0.04, 1.0), f0Dielectric, n, mi.view, 1.0, s.emission_color);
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
    if (!ReadTextFile(viewer.m_ShaderDirectory + "/pbr_lighting.hlsli", lighting))
    {
        viewer.m_GraphState = ProgramState::FAILED;
        viewer.m_GraphError = "pbr_lighting.hlsli not found in the shader directory";
        return;
    }
    viewer.m_GraphService = &service;
    viewer.m_GraphKey = key;
    const size_t slots = std::max<size_t>(params.size(), 1);
    viewer.m_GraphPendingParams.assign(slots * 4, 0.0f);
    for (size_t i = 0; i < params.size(); ++i)
    {
        viewer.m_GraphPendingParams[i * 4 + 0] = params[i].m_X;
        viewer.m_GraphPendingParams[i * 4 + 1] = params[i].m_Y;
        viewer.m_GraphPendingParams[i * 4 + 2] = params[i].m_Z;
        viewer.m_GraphPendingParams[i * 4 + 3] = params[i].m_W;
    }
    if (core::IsInvalidHandle(viewer.m_GraphPipeline))
    {
        viewer.m_GraphParams = viewer.m_GraphPendingParams;  // nothing draws with an older layout yet
    }
    // The frame constants of the viewer take fragment slot 1 here: slot 0 belongs to the generated MaterialParams block.
    const std::string text = "#define PBR_FRAME_REGISTER b1\n#define PBR_FRAME_BINDING 1\n" + lighting +
                             MaterialTextureDeclarations() + materialHlsl + GRAPH_TAIL;
    material::Submit
    (
        service,
        { .m_Key = key * 2 + GRAPH_KEY_PART,
          .m_Hlsl = text,
          .m_Target = MaterialShaderTarget(*viewer.m_Device),
          .m_Entry = "PSGraph",
          .m_Profile = "ps_6_0" }
    );
    viewer.m_GraphState = ProgramState::COMPILING;
}

void ViewerSetGraphParam(ModelViewer& viewer, u32 slot, const material::Vec4& value)
{
    for (std::vector<f32>* block : { &viewer.m_GraphParams, &viewer.m_GraphPendingParams })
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
    viewer.m_UseGraph = use;
}

bool ViewerSetGraphTexture(ModelViewer& viewer, u32 slot, const u8* rgba, u32 width, u32 height)
{
    Device& device = *viewer.m_Device;
    if (slot >= MATERIAL_TEXTURE_SLOTS)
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

ProgramState ViewerPollGraphMaterial(ModelViewer& viewer)
{
    if (viewer.m_GraphService == nullptr || viewer.m_GraphState == ProgramState::EMPTY)
    {
        return viewer.m_GraphState;
    }
    Device& device = *viewer.m_Device;
    material::ShaderResult result;
    material::Query
    (
        *viewer.m_GraphService,
        viewer.m_GraphKey * 2 + GRAPH_KEY_PART,
        MaterialShaderTarget(device),
        &result
    );
    if (result.m_State == material::ShaderState::COMPILING)
    {
        viewer.m_GraphState = ProgramState::COMPILING;
        return viewer.m_GraphState;
    }
    if (result.m_State == material::ShaderState::FAILED)
    {
        viewer.m_GraphError = result.m_Error;
        viewer.m_GraphState = ProgramState::FAILED;  // the previous pipeline (last known good) stays
        return viewer.m_GraphState;
    }
    if (result.m_State != material::ShaderState::READY)
    {
        return viewer.m_GraphState;
    }
    if (result.m_Hash == viewer.m_GraphBlobHash && !core::IsInvalidHandle(viewer.m_GraphPipeline))
    {
        viewer.m_GraphState = ProgramState::READY;
        return viewer.m_GraphState;
    }
    DestroyPipeline(device, viewer.m_GraphPipeline);
    DestroyPipeline(device, viewer.m_GraphPipelineBothSides);
    DestroyShader(device, viewer.m_GraphPixel);
    // The blob is already for this device backend, so it goes into both slots; CreateShader picks one.
    viewer.m_GraphPixel = CreateShader
    (
        device,
        { .m_DebugName = "PSGraph",
          .m_Stage = ShaderStage::FRAGMENT,
          .m_Entry = "PSGraph",
          .m_Spirv = result.m_Blob.data(),
          .m_SpirvSize = static_cast<u32>(result.m_Blob.size()),
          .m_Dxil = result.m_Blob.data(),
          .m_DxilSize = static_cast<u32>(result.m_Blob.size()),
          .m_UniformBuffers = 2,
          .m_Samplers = VIEWER_TEXTURE_SLOTS }
    );
    PipelineDesc model;
    model.m_DebugName = "pbr graph";
    model.m_Vertex = viewer.m_ModelVertex;
    model.m_Fragment = viewer.m_GraphPixel;
    model.m_Slots[0] = { .m_Pitch = sizeof(Vertex), .m_PerInstance = false };
    model.m_SlotCount = 1;
    model.m_Attributes[0] = { .m_Location = 0,
                              .m_Slot = 0,
                              .m_Format = VertexFormat::FLOAT3,
                              .m_Offset = offsetof(Vertex, m_Position) };
    model.m_Attributes[1] = { .m_Location = 1,
                              .m_Slot = 0,
                              .m_Format = VertexFormat::FLOAT3,
                              .m_Offset = offsetof(Vertex, m_Normal) };
    model.m_Attributes[2] = { .m_Location = 2,
                              .m_Slot = 0,
                              .m_Format = VertexFormat::FLOAT2,
                              .m_Offset = offsetof(Vertex, m_Uv) };
    model.m_AttributeCount = 3;
    viewer.m_GraphPipeline = CreatePipeline(device, model);
    model.m_CullBack = false;
    viewer.m_GraphPipelineBothSides = CreatePipeline(device, model);
    if (core::IsInvalidHandle(viewer.m_GraphPipeline) || core::IsInvalidHandle(viewer.m_GraphPipelineBothSides))
    {
        viewer.m_GraphState = ProgramState::FAILED;
        viewer.m_GraphError = "pipeline creation failed";
        return viewer.m_GraphState;
    }
    viewer.m_GraphParams = viewer.m_GraphPendingParams;
    viewer.m_GraphBlobHash = result.m_Hash;
    viewer.m_GraphState = ProgramState::READY;
    return viewer.m_GraphState;
}

ProgramState ViewerWaitGraphMaterial(ModelViewer& viewer)
{
    if (viewer.m_GraphService != nullptr)
    {
        material::WaitIdle(*viewer.m_GraphService);
    }
    return ViewerPollGraphMaterial(viewer);
}

bool ViewerRender(ModelViewer& viewer, const ViewerView& view, std::vector<u8>* pixels)
{
    PROFILE_ZONE("render::ViewerRender");
    Device& device = *viewer.m_Device;
    if (viewer.m_Draws.empty() || core::IsInvalidHandle(viewer.m_SpecularCube))
    {
        return false;
    }
    // Orbit camera: looks at the centre of the model's bounding sphere from a distance that fits it.
    const f32 radius = std::fmax(viewer.m_Bounds.m_Radius, 1e-3f);
    const f32 distance = radius / std::sin(view.m_FieldOfView * 0.5f) * FIT_MARGIN * view.m_Distance;
    const Vec3 orbitCentre = viewer.m_Bounds.m_Center;
    const Vec3 eye = orbitCentre + Vec3{ std::cos(view.m_Pitch) * std::sin(view.m_Yaw),
                                         std::sin(view.m_Pitch),
                                         std::cos(view.m_Pitch) * std::cos(view.m_Yaw) } *
                                       distance;
    const f32 aspect = static_cast<f32>(viewer.m_Width) / static_cast<f32>(viewer.m_Height);
    const Mat4 viewProjection = Multiply
    (
        Perspective
        (
            view.m_FieldOfView,
            aspect,
            std::fmax(distance - radius * 2.0f, radius * 0.05f),
            distance + radius * 4.0f
        ),
        LookAt(eye, orbitCentre, { 0.0f, 1.0f, 0.0f })
    );
    ViewConstantsVertex viewConstants = {};
    viewConstants.m_ViewProj = viewProjection;
    viewConstants.m_InverseViewProj = Invert(viewProjection);
    FrameConstantsFragment frameConstants = {};
    frameConstants.m_CameraPosition[0] = eye.m_X;
    frameConstants.m_CameraPosition[1] = eye.m_Y;
    frameConstants.m_CameraPosition[2] = eye.m_Z;
    std::memcpy(frameConstants.m_Sh, viewer.m_Sh, sizeof frameConstants.m_Sh);
    frameConstants.m_Settings[0] = view.m_Exposure;
    frameConstants.m_Settings[1] = static_cast<f32>(viewer.m_SpecularMips - 1);

    ViewerPollGraphMaterial(viewer);
    const bool useGraph = viewer.m_UseGraph && !core::IsInvalidHandle(viewer.m_GraphPipeline);
    if (!BeginFrame(device))
    {
        return false;
    }
    FrameGraph& graph = viewer.m_Graph;
    FgReset(graph);
    const FgTexture target = FgImport
    (
        graph,
        { .m_Name = "ViewerColor",
          .m_Width = viewer.m_Width,
          .m_Height = viewer.m_Height,
          .m_Format = FgFormat::RGBA8 },
        false,
        FgPackTexture(viewer.m_Color)
    );
    FgMarkOutput(graph, target);
    FgAddPass
    (
        graph,
        "Viewer",
        [&](FgPassBuilder& builder)
        {
            FgAttachmentDecl colorDecl = { .m_HasClear = true };
            for (u32 c = 0; c < 4; ++c)
            {
                colorDecl.m_Clear.m_Value[c] = PIPELINE_CLEAR_COLOR[c];
            }
            FgWriteColor(builder, target, colorDecl);
            const FgTexture depth = FgCreate
            (
                builder,
                { .m_Name = "ViewerDepth",
                  .m_Width = viewer.m_Width,
                  .m_Height = viewer.m_Height,
                  .m_Format = FgFormat::D32F }
            );
            FgAttachmentDecl depthDecl = { .m_HasClear = true };
            depthDecl.m_Clear.m_Value[0] = 1.0f;
            FgWriteDepth(builder, depth, depthDecl);
        },
        [&](const FgPassContext& context)
        {
            SDL_GPURenderPass* pass = static_cast<SDL_GPURenderPass*>(context.m_Native);
            const TextureRes* specular = core::FindHandlePoolItem(device.m_Textures, viewer.m_SpecularCube);
            const TextureRes* brdf = core::FindHandlePoolItem(device.m_Textures, viewer.m_BrdfTable);
            // Uniforms are pushed after the pipeline they belong to is bound (SDL checks the slots against the pipeline).
            const auto pushViewAndFrame = [&]()
            {
                SDL_PushGPUVertexUniformData
                (
                    device.m_Command,
                    MODEL_UNIFORM_SLOT_VIEW,
                    &viewConstants,
                    sizeof viewConstants
                );
                SDL_PushGPUFragmentUniformData
                (
                    device.m_Command,
                    FRAGMENT_UNIFORM_SLOT_FRAME,
                    &frameConstants,
                    sizeof frameConstants
                );
            };
            const auto fillEnvironment = [&](SDL_GPUTextureSamplerBinding(&bindings)[VIEWER_TEXTURE_SLOTS])
            {
                bindings[SAMPLER_SLOT_SPECULAR] = { .texture = specular->m_Native, .sampler = specular->m_Sampler };
                bindings[SAMPLER_SLOT_BRDF] = { .texture = brdf->m_Native, .sampler = brdf->m_Sampler };
            };
            // 1. The environment as the background: one triangle over the whole target, no depth.
            {
                const TextureRes* white = core::FindHandlePoolItem(device.m_Textures, viewer.m_DefaultWhite);
                SDL_GPUTextureSamplerBinding bindings[VIEWER_TEXTURE_SLOTS];
                for (u32 slot = 0; slot < VIEWER_TEXTURE_SLOTS; ++slot)
                {
                    bindings[slot] = { .texture = white->m_Native, .sampler = white->m_Sampler };
                }
                fillEnvironment(bindings);
                SDL_BindGPUGraphicsPipeline(pass, GetNative(device, viewer.m_BackgroundPipeline));
                pushViewAndFrame();
                SDL_BindGPUFragmentSamplers(pass, 0, bindings, VIEWER_TEXTURE_SLOTS);
                SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
            }
            // 2. The model: one indexed draw per instance.
            const SDL_GPUBufferBinding vertexBinding = { .buffer = GetNative(device, viewer.m_Vertices), .offset = 0 };
            const SDL_GPUBufferBinding indexBinding = { .buffer = GetNative(device, viewer.m_Indices), .offset = 0 };
            SDL_BindGPUVertexBuffers(pass, 0, &vertexBinding, 1);
            SDL_BindGPUIndexBuffer(pass, &indexBinding, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            // With a ready graph material every draw uses its pipelines (frame constants in fragment slot 1, its parameter block
            // in slot 0, material textures in samplers 0..3); otherwise the model's own materials and pipelines.
            const bool graphDraw = useGraph;
            const PipelineHandle singleSided = graphDraw ? viewer.m_GraphPipeline : viewer.m_ModelPipeline;
            const PipelineHandle doubleSided =
                graphDraw ? viewer.m_GraphPipelineBothSides : viewer.m_ModelPipelineBothSides;
            const u32 frameSlot = graphDraw ? GRAPH_UNIFORM_SLOT_FRAME : FRAGMENT_UNIFORM_SLOT_FRAME;
            bool bothSides = false;
            bool pipelineChanged = true;
            SDL_BindGPUGraphicsPipeline(pass, GetNative(device, singleSided));
            for (const ViewerDraw& draw : viewer.m_Draws)
            {
                const ViewerMaterial& material = viewer.m_Materials[draw.m_Material];
                if (material.m_DoubleSided != bothSides)
                {
                    bothSides = material.m_DoubleSided;
                    SDL_BindGPUGraphicsPipeline(pass, GetNative(device, bothSides ? doubleSided : singleSided));
                    pipelineChanged = true;
                }
                if (pipelineChanged)
                {
                    SDL_PushGPUFragmentUniformData(device.m_Command, frameSlot, &frameConstants, sizeof frameConstants);
                    if (graphDraw)
                    {
                        SDL_PushGPUFragmentUniformData
                        (
                            device.m_Command,
                            0,
                            viewer.m_GraphParams.data(),
                            static_cast<u32>(viewer.m_GraphParams.size() * sizeof(f32))
                        );
                    }
                    pipelineChanged = false;
                }
                std::memcpy(viewConstants.m_WorldRows, draw.m_World.m_V, sizeof viewConstants.m_WorldRows);
                std::memcpy(viewConstants.m_NormalRows, draw.m_NormalRows, sizeof viewConstants.m_NormalRows);
                SDL_PushGPUVertexUniformData
                (
                    device.m_Command,
                    MODEL_UNIFORM_SLOT_VIEW,
                    &viewConstants,
                    sizeof viewConstants
                );
                SDL_GPUTextureSamplerBinding bindings[VIEWER_TEXTURE_SLOTS];
                if (graphDraw)
                {
                    const TextureRes* white = core::FindHandlePoolItem(device.m_Textures, viewer.m_DefaultWhite);
                    for (u32 slot = 0; slot < 5; ++slot)
                    {
                        const TextureRes* texture =
                            slot < MATERIAL_TEXTURE_SLOTS
                                ? core::FindHandlePoolItem(device.m_Textures, viewer.m_GraphTextures[slot])
                                : nullptr;
                        texture = texture != nullptr ? texture : white;
                        bindings[slot] = { .texture = texture->m_Native, .sampler = texture->m_Sampler };
                    }
                    fillEnvironment(bindings);
                    SDL_BindGPUFragmentSamplers(pass, 0, bindings, VIEWER_TEXTURE_SLOTS);
                    SDL_DrawGPUIndexedPrimitives(pass, draw.m_IndexCount, 1, draw.m_FirstIndex, draw.m_VertexOffset, 0);
                    continue;
                }
                MaterialConstants constants = {};
                std::memcpy(constants.m_BaseColor, material.m_BaseColor, sizeof constants.m_BaseColor);
                std::memcpy
                (
                    constants.m_MetalRoughNormalOcclusion,
                    material.m_MetalRoughNormalOcclusion,
                    sizeof constants.m_MetalRoughNormalOcclusion
                );
                std::memcpy(constants.m_EmissiveCutoff, material.m_EmissiveCutoff, sizeof constants.m_EmissiveCutoff);
                SDL_PushGPUFragmentUniformData
                (
                    device.m_Command,
                    FRAGMENT_UNIFORM_SLOT_MATERIAL,
                    &constants,
                    sizeof constants
                );
                for (u32 slot = 0; slot < 5; ++slot)
                {
                    const TextureRes* texture = core::FindHandlePoolItem(device.m_Textures, material.m_Textures[slot]);
                    bindings[slot] = { .texture = texture->m_Native, .sampler = texture->m_Sampler };
                }
                fillEnvironment(bindings);
                SDL_BindGPUFragmentSamplers(pass, 0, bindings, VIEWER_TEXTURE_SLOTS);
                SDL_DrawGPUIndexedPrimitives(pass, draw.m_IndexCount, 1, draw.m_FirstIndex, draw.m_VertexOffset, 0);
            }
        }
    );
    if (pixels != nullptr)
    {
        FgAddPass
        (
            graph,
            "Readback",
            [&](FgPassBuilder& builder)
            {
                FgReadback(builder, target);
            },
            [](const FgPassContext&)
            {
            }
        );
    }
    FgExecuteResult executed;
    if (FgCompile(graph, viewer.m_FgPool))
    {
        executed = FgExecute(graph, viewer.m_FgPool, viewer.m_FgGpu, device);
        FgTrimGpuPool(viewer.m_FgPool, viewer.m_FgGpu, device);
    }
    else
    {
        CORE_LOG_ERROR("render: viewer frame graph invalid: %s", FgDescribe(graph).c_str());
    }
    return EndFrame(device, executed.m_ReadbackTexture, pixels) && executed.m_Ok;
}
}  // namespace render
