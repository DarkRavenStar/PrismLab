// source/render/renderer.cpp
// The CPU-driven forward renderer on SDL GPU.
#include "renderer.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>
#include <core/log.h>
#include <profile/profile.h>

namespace render
{
namespace
{
// Layout of the constant buffer in forward.hlsl.
struct FrameConstants
{
    Mat4 m_ViewProj;
    f32 m_CameraPosition[4];
    f32 m_LightDirection[4];
    f32 m_LightColor[4];
    f32 m_AmbientColor[4];
};
static_assert(sizeof(FrameConstants) == 128);

constexpr u32 MIN_BUFFER_BYTES = 256;  // SDL does not accept empty buffers
constexpr f32 GROWTH_FACTOR = 1.5f;
constexpr u32 VERTEX_PITCH = sizeof(Vertex);
constexpr u32 INSTANCE_ROW_PITCH = sizeof(u32);

bool ReadFile(const char* directory, const char* name, std::vector<u8>& out)
{
    char path[512];
    std::snprintf(path, sizeof path, "%s/%s", directory, name);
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

void Fill4(f32 (&out)[4], Vec3 v, f32 w = 0.0f)
{
    out[0] = v.m_X;
    out[1] = v.m_Y;
    out[2] = v.m_Z;
    out[3] = w;
}

// Makes sure `handle` is a buffer of at least `bytes`; recreates it (growing by GROWTH_FACTOR) when it is not. True when
// the buffer is new and holds no data yet.
bool EnsureBuffer(Device& device, BufferHandle& handle, u32& capacityBytes, u32 bytes, u32 usage, const char* name)
{
    if (capacityBytes >= bytes && !core::HandleIsNull(handle))
    {
        return false;
    }
    DestroyBuffer(device, handle);
    capacityBytes = std::max({ MIN_BUFFER_BYTES, bytes, static_cast<u32>(static_cast<f32>(bytes) * GROWTH_FACTOR) });
    handle = CreateBuffer(device, { .m_DebugName = name, .m_Size = capacityBytes, .m_Usage = usage });
    return true;
}

// Receives the decoded draw stream and records the draws.
struct GpuDrawSink
{
    SDL_GPURenderPass* m_Pass = nullptr;
    const MeshTable* m_Meshes = nullptr;
    const MeshRec* m_Mesh = nullptr;

    void SetPipeline(u32)
    {
    }  // one pipeline in R1; the pipeline switch is a no-op until materials bring permutations
    void SetMesh(u32 mesh)
    {
        m_Mesh = &m_Meshes->m_Pool.items[mesh];
    }
    void Draw(u32 firstInstance, u32 instanceCount)
    {
        SDL_DrawGPUIndexedPrimitives
        (
            m_Pass,
            m_Mesh->m_IndexCount,
            instanceCount,
            m_Mesh->m_FirstIndex,
            m_Mesh->m_BaseVertex,
            firstInstance
        );
    }
};
}  // namespace

void DefaultShaderDirectory(char* out, u32 size)
{
    const char* base = SDL_GetBasePath();
    std::snprintf(out, size, "%sshaders", base ? base : "./");
}

bool LoadShaderBlobs(const char* directory, ShaderBlobs& blobs)
{
    const bool ok = ReadFile(directory, "forward.VSMain.spv", blobs.m_VertexSpirv) &&
                    ReadFile(directory, "forward.VSMain.dxil", blobs.m_VertexDxil) &&
                    ReadFile(directory, "forward.PSMain.spv", blobs.m_FragmentSpirv) &&
                    ReadFile(directory, "forward.PSMain.dxil", blobs.m_FragmentDxil);
    if (!ok)
    {
        CORE_LOG_WARN
        (
            "render: shader blobs not found in %s (run tools/compile_shaders.py; needs DXC from the Vulkan SDK)",
            directory
        );
    }
    return ok;
}

bool CreateRenderer(Renderer& renderer, Device& device, u32 width, u32 height, const ShaderBlobs& blobs)
{
    renderer = Renderer{};
    renderer.m_Device = &device;
    renderer.m_Width = width;
    renderer.m_Height = height;
    renderer.m_Color = CreateTexture
    (
        device,
        { .m_DebugName = "PreviewColor", .m_Width = width, .m_Height = height, .m_Format = TextureFormat::RGBA8 }
    );
    renderer.m_Depth = CreateTexture
    (
        device,
        { .m_DebugName = "PreviewDepth", .m_Width = width, .m_Height = height, .m_Format = TextureFormat::D32F }
    );
    renderer.m_VertexShader = CreateShader
    (
        device,
        { .m_DebugName = "forward.VSMain",
          .m_Stage = ShaderStage::VERTEX,
          .m_Entry = "VSMain",
          .m_Spirv = blobs.m_VertexSpirv.data(),
          .m_SpirvSize = static_cast<u32>(blobs.m_VertexSpirv.size()),
          .m_Dxil = blobs.m_VertexDxil.data(),
          .m_DxilSize = static_cast<u32>(blobs.m_VertexDxil.size()),
          .m_StorageBuffers = 1,
          .m_UniformBuffers = 1 }
    );
    renderer.m_FragmentShader = CreateShader
    (
        device,
        { .m_DebugName = "forward.PSMain",
          .m_Stage = ShaderStage::FRAGMENT,
          .m_Entry = "PSMain",
          .m_Spirv = blobs.m_FragmentSpirv.data(),
          .m_SpirvSize = static_cast<u32>(blobs.m_FragmentSpirv.size()),
          .m_Dxil = blobs.m_FragmentDxil.data(),
          .m_DxilSize = static_cast<u32>(blobs.m_FragmentDxil.size()),
          .m_StorageBuffers = 1,
          .m_UniformBuffers = 1 }
    );
    PipelineDesc pipeline;
    pipeline.m_DebugName = "forward";
    pipeline.m_Vertex = renderer.m_VertexShader;
    pipeline.m_Fragment = renderer.m_FragmentShader;
    pipeline.m_Slots[0] = { .m_Pitch = VERTEX_PITCH, .m_PerInstance = false };
    pipeline.m_Slots[1] = { .m_Pitch = INSTANCE_ROW_PITCH, .m_PerInstance = true };
    pipeline.m_SlotCount = 2;
    pipeline.m_Attributes[0] = { .m_Location = 0,
                                 .m_Slot = 0,
                                 .m_Format = VertexFormat::FLOAT3,
                                 .m_Offset = offsetof(Vertex, m_Position) };
    pipeline.m_Attributes[1] = { .m_Location = 1,
                                 .m_Slot = 0,
                                 .m_Format = VertexFormat::FLOAT3,
                                 .m_Offset = offsetof(Vertex, m_Normal) };
    pipeline.m_Attributes[2] = { .m_Location = 2,
                                 .m_Slot = 0,
                                 .m_Format = VertexFormat::FLOAT2,
                                 .m_Offset = offsetof(Vertex, m_Uv) };
    pipeline.m_Attributes[3] = { .m_Location = 3, .m_Slot = 1, .m_Format = VertexFormat::UINT1, .m_Offset = 0 };
    pipeline.m_AttributeCount = 4;
    renderer.m_Pipeline = CreatePipeline(device, pipeline);
    const bool ok = !core::HandleIsNull(renderer.m_Color) && !core::HandleIsNull(renderer.m_Depth) &&
                    !core::HandleIsNull(renderer.m_Pipeline);
    if (!ok)
    {
        DestroyRenderer(renderer);
    }
    return ok;
}

void DestroyRenderer(Renderer& renderer)
{
    if (renderer.m_Device != nullptr)
    {
        Device& device = *renderer.m_Device;
        DestroyBuffer(device, renderer.m_Vertices);
        DestroyBuffer(device, renderer.m_Indices);
        DestroyBuffer(device, renderer.m_Instances);
        DestroyBuffer(device, renderer.m_Materials);
        DestroyBuffer(device, renderer.m_InstanceRows);
        DestroyPipeline(device, renderer.m_Pipeline);
        DestroyShader(device, renderer.m_VertexShader);
        DestroyShader(device, renderer.m_FragmentShader);
        DestroyTexture(device, renderer.m_Color);
        DestroyTexture(device, renderer.m_Depth);
    }
    renderer = Renderer{};
}

bool RenderScene(
    Renderer& renderer,
    const MeshTable& meshes,
    const MaterialTable& materials,
    InstanceTable& instances,
    const CullView& cullView,
    const ViewParams& view,
    FrameStats& stats,
    std::vector<u8>* readback
)
{
    PROFILE_ZONE("render::RenderScene");
    Device& device = *renderer.m_Device;
    const f64 frameStart = NowSeconds();
    if (!BeginFrame(device))
    {
        return false;
    }

    // --- sync the GPU mirror of the tables: only what changed
    const f64 syncStart = NowSeconds();
    u32 dirtyRows = 0;
    {
        PROFILE_ZONE("render::SyncTables");
        if (renderer.m_GeometryVersion != meshes.m_GeometryVersion)
        {
            const u32 vertexBytes = static_cast<u32>(meshes.m_Vertices.size() * sizeof(Vertex));
            const u32 indexBytes = static_cast<u32>(meshes.m_Indices.size() * sizeof(u32));
            EnsureBuffer
            (
                device,
                renderer.m_Vertices,
                renderer.m_VertexBytes,
                vertexBytes,
                BUFFER_USAGE_VERTEX,
                "Vertices"
            );
            EnsureBuffer(device, renderer.m_Indices, renderer.m_IndexBytes, indexBytes, BUFFER_USAGE_INDEX, "Indices");
            UploadToBuffer(device, renderer.m_Vertices, 0, meshes.m_Vertices.data(), vertexBytes);
            UploadToBuffer(device, renderer.m_Indices, 0, meshes.m_Indices.data(), indexBytes);
            renderer.m_GeometryVersion = meshes.m_GeometryVersion;
        }
        if (renderer.m_MaterialVersion != materials.m_Version)
        {
            PackMaterialsGpu(materials, renderer.m_MaterialStaging);
            const u32 bytes = static_cast<u32>(renderer.m_MaterialStaging.size() * sizeof(MaterialGpu));
            EnsureBuffer
            (
                device,
                renderer.m_Materials,
                renderer.m_MaterialBytes,
                bytes,
                BUFFER_USAGE_STORAGE_READ,
                "Materials"
            );
            UploadToBuffer(device, renderer.m_Materials, 0, renderer.m_MaterialStaging.data(), bytes);
            renderer.m_MaterialVersion = materials.m_Version;
        }
        const u32 rowCount = InstanceRowCount(instances);
        const u32 needBytes = rowCount * static_cast<u32>(sizeof(InstanceGpu));
        u32 capacityBytes = renderer.m_InstanceCapacity * static_cast<u32>(sizeof(InstanceGpu));
        const bool recreated = EnsureBuffer
        (
            device,
            renderer.m_Instances,
            capacityBytes,
            needBytes,
            BUFFER_USAGE_STORAGE_READ,
            "Instances"
        );
        renderer.m_InstanceCapacity = capacityBytes / static_cast<u32>(sizeof(InstanceGpu));
        if (recreated)
        {
            renderer.m_Ranges.assign(1, { 0, rowCount });  // a new buffer holds nothing: upload every row
        }
        else
        {
            CollectDirtyRanges(instances.m_Dirty, rowCount, renderer.m_Ranges);
        }
        for (const RowRange& range : renderer.m_Ranges)
        {
            // Pack straight into the upload ring, in pieces that fit it.
            constexpr u32 PIECE_ROWS = UPLOAD_RING_BYTES / sizeof(InstanceGpu) / 2;
            for (u32 done = 0; done < range.m_Count; done += PIECE_ROWS)
            {
                const RowRange piece = { range.m_First + done, std::min(PIECE_ROWS, range.m_Count - done) };
                void* target = BeginUploadToBuffer
                (
                    device,
                    renderer.m_Instances,
                    piece.m_First * static_cast<u32>(sizeof(InstanceGpu)),
                    piece.m_Count * static_cast<u32>(sizeof(InstanceGpu))
                );
                PackInstancesGpu(instances, piece, static_cast<InstanceGpu*>(target));
            }
            dirtyRows += range.m_Count;
        }
        ClearDirty(instances.m_Dirty);
    }

    // --- cull, sort, build the stream (CPU)
    PrepareDrawStream(instances, materials, cullView, renderer.m_Scratch, renderer.m_Stream, stats);
    stats.m_TrianglesSubmitted = CountStreamTriangles(renderer.m_Stream, meshes);

    // --- the per-draw instance row list
    {
        const u32 rowBytes = static_cast<u32>(renderer.m_Stream.m_InstanceRows.size() * sizeof(u32));
        EnsureBuffer
        (
            device,
            renderer.m_InstanceRows,
            renderer.m_InstanceRowsCapacity,
            rowBytes,
            BUFFER_USAGE_VERTEX,
            "InstanceRows"
        );
        if (rowBytes != 0)
        {
            UploadToBuffer(device, renderer.m_InstanceRows, 0, renderer.m_Stream.m_InstanceRows.data(), rowBytes);
        }
    }
    FlushUploads(device);
    stats.m_DirtyRowsUploaded = dirtyRows;
    stats.m_BytesUploaded = static_cast<u32>(std::min<u64>(device.m_BytesUploadedThisFrame, 0xffffffffu));
    stats.m_UploadMs = static_cast<f32>((NowSeconds() - syncStart) * 1000.0) - stats.m_CpuMs;

    // --- the forward pass
    {
        PROFILE_ZONE("render::ForwardPass");
        SDL_GPUColorTargetInfo color = {};
        color.texture = GetNative(device, renderer.m_Color);
        color.clear_color = { view.m_ClearColor[0], view.m_ClearColor[1], view.m_ClearColor[2], view.m_ClearColor[3] };
        color.load_op = SDL_GPU_LOADOP_CLEAR;
        color.store_op = SDL_GPU_STOREOP_STORE;
        SDL_GPUDepthStencilTargetInfo depth = {};
        depth.texture = GetNative(device, renderer.m_Depth);
        depth.clear_depth = 1.0f;
        depth.load_op = SDL_GPU_LOADOP_CLEAR;
        depth.store_op = SDL_GPU_STOREOP_DONT_CARE;
        SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(device.m_Command, &color, 1, &depth);
        if (pass != nullptr)
        {
            const bool overridden = !core::HandleIsNull(renderer.m_Override.m_Pipeline);
            SDL_BindGPUGraphicsPipeline
            (
                pass,
                GetNative(device, overridden ? renderer.m_Override.m_Pipeline : renderer.m_Pipeline)
            );
            FrameConstants constants = {};
            constants.m_ViewProj = view.m_ViewProj;
            Fill4(constants.m_CameraPosition, view.m_CameraPosition);
            Fill4(constants.m_LightDirection, view.m_LightDirection);
            Fill4(constants.m_LightColor, view.m_LightColor);
            Fill4(constants.m_AmbientColor, view.m_AmbientColor);
            SDL_PushGPUVertexUniformData(device.m_Command, 0, &constants, sizeof constants);
            if (overridden)
            {
                // Compiled material: slot 0 = its parameter block (the contract of source/material), slot 1 = frame constants.
                SDL_PushGPUFragmentUniformData
                (
                    device.m_Command,
                    0,
                    renderer.m_Override.m_Params,
                    renderer.m_Override.m_ParamBytes
                );
                SDL_PushGPUFragmentUniformData(device.m_Command, 1, &constants, sizeof constants);
                SDL_GPUTextureSamplerBinding samplers[MATERIAL_TEXTURE_SLOTS] = {};
                for (u32 slot = 0; slot < MATERIAL_TEXTURE_SLOTS; ++slot)
                {
                    const TextureRes* texture =
                        core::HandleGet(device.m_Textures, renderer.m_Override.m_Textures[slot]);
                    samplers[slot] = { .texture = texture ? texture->m_Native : nullptr,
                                       .sampler = texture ? texture->m_Sampler : nullptr };
                }
                SDL_BindGPUFragmentSamplers(pass, 0, samplers, MATERIAL_TEXTURE_SLOTS);
            }
            else
            {
                SDL_PushGPUFragmentUniformData(device.m_Command, 0, &constants, sizeof constants);
            }
            SDL_GPUBuffer* instanceBuffer = GetNative(device, renderer.m_Instances);
            SDL_GPUBuffer* materialBuffer = GetNative(device, renderer.m_Materials);
            SDL_BindGPUVertexStorageBuffers(pass, 0, &instanceBuffer, 1);
            if (!overridden)
            {
                SDL_BindGPUFragmentStorageBuffers(pass, 0, &materialBuffer, 1);
            }
            const SDL_GPUBufferBinding vertexBindings[2] = {
                { .buffer = GetNative(device, renderer.m_Vertices), .offset = 0 },
                { .buffer = GetNative(device, renderer.m_InstanceRows), .offset = 0 },
            };
            SDL_BindGPUVertexBuffers(pass, 0, vertexBindings, 2);
            const SDL_GPUBufferBinding indexBinding = { .buffer = GetNative(device, renderer.m_Indices), .offset = 0 };
            SDL_BindGPUIndexBuffer(pass, &indexBinding, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            GpuDrawSink sink = { .m_Pass = pass, .m_Meshes = &meshes };
            ExecuteDrawStream(renderer.m_Stream, sink);
            SDL_EndGPURenderPass(pass);
        }
    }
    const bool ok = EndFrame(device, renderer.m_Color, readback);
    stats.m_GpuMs =
        static_cast<f32>((NowSeconds() - frameStart) * 1000.0);  // wall time of the whole frame incl. the GPU wait
    return ok;
}
}  // namespace render
