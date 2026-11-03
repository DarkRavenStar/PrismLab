// source/render/GpuCuller.cpp
// GPU frustum culling and compaction on SDL GPU compute.
#include "GpuCuller.h"

#include <algorithm>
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
constexpr u32 MIN_BUFFER_BYTES = 256;
constexpr u32 DRAW_ARGUMENTS_BYTES = sizeof(SDL_GPUIndexedIndirectDrawCommand);
constexpr u32 READ_ONLY_BUFFER_COUNT = 2;   // records, meshes
constexpr u32 READ_WRITE_BUFFER_COUNT = 3;  // state, visible, args

struct CullParameters
{
    f32 m_Planes[24];
    u32 m_InstanceCount;
    u32 m_MeshSlotCount;
    u32 m_PassBit;
    u32 m_Padding;
};
static_assert(sizeof(CullParameters) == 112);

const char* const KERNEL_NAMES[CULL_KERNEL_COUNT] = { "CSReset", "CSCount", "CSOffsets", "CSScatter" };

bool ReadBlob(const char* directory, const char* kernel, const char* extension, std::vector<u8>& out)
{
    char path[512];
    std::snprintf(path, sizeof path, "%s/cull.%s.%s", directory, kernel, extension);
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

// Makes `handle` a buffer of at least `bytes` (grown by half); true when it was created anew.
bool EnsureBuffer(Device& device, BufferHandle& handle, u32 bytes, u32 usage, const char* name)
{
    BufferResource* current = core::FindHandlePoolItem(device.m_Buffers, handle);
    if (current != nullptr && current->m_Size >= bytes)
    {
        return false;
    }
    DestroyBuffer(device, handle);
    const u32 size = std::max({ MIN_BUFFER_BYTES, bytes, static_cast<u32>(static_cast<u64>(bytes) * 3 / 2) });
    handle = CreateBuffer(device, { .m_DebugName = name, .m_Size = size, .m_Usage = usage });
    return true;
}
}  // namespace

bool CreateGpuCuller(GpuCuller& culler, Device& device, const char* shaderDir)
{
    culler = GpuCuller{};
    culler.m_Device = &device;
    for (u32 k = 0; k < CULL_KERNEL_COUNT; ++k)
    {
        std::vector<u8> spirv;
        std::vector<u8> dxil;
        if (!ReadBlob(shaderDir, KERNEL_NAMES[k], "spv", spirv) || !ReadBlob(shaderDir, KERNEL_NAMES[k], "dxil", dxil))
        {
            DestroyGpuCuller(culler);
            return false;
        }
        const u32 threads = (k == 2) ? 1u : CULL_THREADS_PER_GROUP;  // CSOffsets is a single thread
        culler.m_Kernels[k] = CreateComputePipeline
        (
            device,
            { .m_DebugName = KERNEL_NAMES[k],
              .m_EntryPoint = KERNEL_NAMES[k],
              .m_Spirv = spirv.data(),
              .m_SpirvSize = static_cast<u32>(spirv.size()),
              .m_Dxil = dxil.data(),
              .m_DxilSize = static_cast<u32>(dxil.size()),
              .m_ReadOnlyStorageBufferCount = READ_ONLY_BUFFER_COUNT,
              .m_ReadWriteStorageBufferCount = READ_WRITE_BUFFER_COUNT,
              .m_UniformBufferCount = 1,
              .m_ThreadCountX = threads,
              .m_ThreadCountY = 1,
              .m_ThreadCountZ = 1 }
        );
        if (core::IsInvalidHandle(culler.m_Kernels[k]))
        {
            DestroyGpuCuller(culler);
            return false;
        }
    }
    return true;
}

GpuCullingProbe ProbeGpuCulling(Device& device, const char* shaderDir)
{
    GpuCuller probe;
    if (!CreateGpuCuller(probe, device, shaderDir))
    {
        return { false, false, "compute culling shaders or compute pipelines are not available" };
    }
    DestroyGpuCuller(probe);
    const char* platform = SDL_GetPlatform();
    const bool isMobile =
        platform != nullptr && (std::strcmp(platform, "Android") == 0 || std::strcmp(platform, "iOS") == 0 ||
                                std::strcmp(platform, "OpenHarmony") == 0);
    if (isMobile)
    {
        return { true, false, "supported, but the CPU path is the default on mobile (not measured on a device)" };
    }
    return { true, true, "compute pipelines created; desktop-class platform" };
}

void DestroyGpuCuller(GpuCuller& culler)
{
    if (culler.m_Device != nullptr)
    {
        for (ComputePipelineHandle& kernel : culler.m_Kernels)
        {
            DestroyComputePipeline(*culler.m_Device, kernel);
        }
        DestroyBuffer(*culler.m_Device, culler.m_CullRecords);
        DestroyBuffer(*culler.m_Device, culler.m_MeshRecords);
        DestroyBuffer(*culler.m_Device, culler.m_State);
        DestroyBuffer(*culler.m_Device, culler.m_VisibleRows);
        DestroyBuffer(*culler.m_Device, culler.m_DrawArguments);
    }
    culler = GpuCuller{};
}

void UploadCullTables(
    GpuCuller& culler,
    const MeshTable& meshes,
    const InstanceTable& instances,
    bool allRows,
    const std::vector<RowRange>& ranges
)
{
    PROFILE_ZONE("render::UploadCullTables");
    Device& device = *culler.m_Device;
    const u32 rows = InstanceRowCount(instances);
    const bool recreated = EnsureBuffer
    (
        device,
        culler.m_CullRecords,
        rows * static_cast<u32>(sizeof(CullRecordGpu)),
        BUFFER_USAGE_COMPUTE_READ,
        "CullRecords"
    );
    culler.m_RowCount = rows;
    std::vector<RowRange> full;
    const std::vector<RowRange>* rangesToUpload = &ranges;
    if (recreated || allRows)
    {
        full.push_back({ 0, rows });
        rangesToUpload = &full;
    }
    constexpr u32 PIECE_ROWS = UPLOAD_RING_BYTES / sizeof(CullRecordGpu) / 2;
    for (const RowRange& range : *rangesToUpload)
    {
        for (u32 done = 0; done < range.m_Count; done += PIECE_ROWS)
        {
            const RowRange piece = { range.m_First + done, std::min(PIECE_ROWS, range.m_Count - done) };
            void* target = BeginUploadToBuffer
            (
                device,
                culler.m_CullRecords,
                piece.m_First * static_cast<u32>(sizeof(CullRecordGpu)),
                piece.m_Count * static_cast<u32>(sizeof(CullRecordGpu))
            );
            PackCullRecords(instances, piece, static_cast<CullRecordGpu*>(target));
        }
    }
    if (culler.m_MeshVersion != meshes.m_GeometryVersion)
    {
        PackMeshRecordsGpu(meshes, culler.m_MeshStaging);
        culler.m_MeshSlotCount = static_cast<u32>(culler.m_MeshStaging.size());
        const u32 meshBytes = culler.m_MeshSlotCount * static_cast<u32>(sizeof(MeshRecordGpu));
        EnsureBuffer(device, culler.m_MeshRecords, meshBytes, BUFFER_USAGE_COMPUTE_READ, "CullMeshes");
        UploadToBuffer(device, culler.m_MeshRecords, 0, culler.m_MeshStaging.data(), meshBytes);
        culler.m_MeshVersion = meshes.m_GeometryVersion;
    }
    // The outputs: counters per mesh slot, the visible rows (at most one per instance row), one draw per mesh slot.
    EnsureBuffer(device, culler.m_State, (culler.m_MeshSlotCount * 3 + 1) * 4, BUFFER_USAGE_COMPUTE_WRITE, "CullState");
    EnsureBuffer
    (
        device,
        culler.m_VisibleRows,
        std::max(rows, 1u) * 4,
        BUFFER_USAGE_COMPUTE_WRITE | BUFFER_USAGE_VERTEX,
        "CullVisible"
    );
    EnsureBuffer
    (
        device,
        culler.m_DrawArguments,
        std::max(culler.m_MeshSlotCount, 1u) * DRAW_ARGUMENTS_BYTES,
        BUFFER_USAGE_COMPUTE_WRITE | BUFFER_USAGE_INDIRECT,
        "CullArgs"
    );
}

bool RecordGpuCull(GpuCuller& culler, const CullView& view)
{
    PROFILE_ZONE("render::RecordGpuCull");
    Device& device = *culler.m_Device;
    FlushUploads(device);  // the tables must be on the GPU before the compute passes read them
    CullParameters parameters = {};
    std::memcpy(parameters.m_Planes, view.m_Frustum.m_Planes, sizeof parameters.m_Planes);
    parameters.m_InstanceCount = culler.m_RowCount;
    parameters.m_MeshSlotCount = culler.m_MeshSlotCount;
    parameters.m_PassBit = PassBit(view.m_Pass);
    SDL_GPUBuffer* readOnly[READ_ONLY_BUFFER_COUNT] = { GetNative(device, culler.m_CullRecords),
                                                        GetNative(device, culler.m_MeshRecords) };
    SDL_GPUStorageBufferReadWriteBinding readWrite[READ_WRITE_BUFFER_COUNT] = {};
    readWrite[0].buffer = GetNative(device, culler.m_State);
    readWrite[1].buffer = GetNative(device, culler.m_VisibleRows);
    readWrite[2].buffer = GetNative(device, culler.m_DrawArguments);
    const u32 groups[CULL_KERNEL_COUNT] = { (culler.m_MeshSlotCount * 3 + 1 + CULL_THREADS_PER_GROUP - 1) /
                                                CULL_THREADS_PER_GROUP,
                                            (culler.m_RowCount + CULL_THREADS_PER_GROUP - 1) / CULL_THREADS_PER_GROUP,
                                            1,
                                            (culler.m_RowCount + CULL_THREADS_PER_GROUP - 1) / CULL_THREADS_PER_GROUP };
    for (u32 k = 0; k < CULL_KERNEL_COUNT; ++k)
    {
        SDL_GPUComputePass* pass =
            SDL_BeginGPUComputePass(device.m_CommandBuffer, nullptr, 0, readWrite, READ_WRITE_BUFFER_COUNT);
        if (pass == nullptr)
        {
            CORE_LOG_ERROR("render: compute pass failed: %s", SDL_GetError());
            return false;
        }
        SDL_BindGPUComputePipeline(pass, GetNative(device, culler.m_Kernels[k]));
        SDL_BindGPUComputeStorageBuffers(pass, 0, readOnly, READ_ONLY_BUFFER_COUNT);
        SDL_PushGPUComputeUniformData(device.m_CommandBuffer, 0, &parameters, sizeof parameters);
        SDL_DispatchGPUCompute(pass, std::max(groups[k], 1u), 1, 1);
        SDL_EndGPUComputePass(pass);
    }
    return true;
}

void QueueGpuCullReadback(GpuCuller& culler, GpuCullReadbackBytes& raw)
{
    Device& device = *culler.m_Device;
    QueueBufferReadback(device, culler.m_State, (culler.m_MeshSlotCount * 3 + 1) * 4, &raw.m_State);
    QueueBufferReadback(device, culler.m_VisibleRows, std::max(culler.m_RowCount, 1u) * 4, &raw.m_Visible);
    QueueBufferReadback
    (
        device,
        culler.m_DrawArguments,
        std::max(culler.m_MeshSlotCount, 1u) * DRAW_ARGUMENTS_BYTES,
        &raw.m_DrawArguments
    );
}

GpuCullReadback DecodeGpuCull(const GpuCuller& culler, const GpuCullReadbackBytes& raw)
{
    GpuCullReadback out;
    const u32 slots = culler.m_MeshSlotCount;
    const u32* state = reinterpret_cast<const u32*>(raw.m_State.data());
    if (raw.m_State.size() >= (slots * 3 + 1) * 4)
    {
        out.m_Counts.assign(state, state + slots);
        out.m_Offsets.assign(state + 2 * slots, state + 3 * slots);
        out.m_Total = state[3 * slots];
    }
    const u32* visible = reinterpret_cast<const u32*>(raw.m_Visible.data());
    out.m_Visible.assign(visible, visible + std::min<size_t>(out.m_Total, raw.m_Visible.size() / 4));
    const SDL_GPUIndexedIndirectDrawCommand* drawArguments =
        reinterpret_cast<const SDL_GPUIndexedIndirectDrawCommand*>(raw.m_DrawArguments.data());
    for (u32 m = 0; m < slots && (m + 1) * DRAW_ARGUMENTS_BYTES <= raw.m_DrawArguments.size(); ++m)
    {
        out.m_DrawInstanceCounts.push_back(drawArguments[m].num_instances);
        out.m_DrawFirstInstances.push_back(drawArguments[m].first_instance);
    }
    return out;
}
}  // namespace render
