// source/render/gpu_cull.cpp
// GPU frustum culling and compaction on SDL GPU compute.
#include "gpu_cull.h"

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
constexpr u32 MIN_BYTES = 256;
constexpr u32 ARG_BYTES = sizeof(SDL_GPUIndexedIndirectDrawCommand);
constexpr u32 READ_ONLY_BUFFERS = 2;   // records, meshes
constexpr u32 READ_WRITE_BUFFERS = 3;  // state, visible, args

struct CullParams
{
    f32 m_Planes[24];
    u32 m_InstanceCount;
    u32 m_MeshSlots;
    u32 m_PassBit;
    u32 m_Pad;
};
static_assert(sizeof(CullParams) == 112);

const char* const KERNEL_NAMES[CULL_KERNELS] = { "CSReset", "CSCount", "CSOffsets", "CSScatter" };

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
bool Ensure(Device& device, BufferHandle& handle, u32 bytes, u32 usage, const char* name)
{
    BufferRes* current = core::FindHandlePoolItem(device.m_Buffers, handle);
    if (current != nullptr && current->m_Size >= bytes)
    {
        return false;
    }
    DestroyBuffer(device, handle);
    const u32 size = std::max({ MIN_BYTES, bytes, static_cast<u32>(static_cast<u64>(bytes) * 3 / 2) });
    handle = CreateBuffer(device, { .m_DebugName = name, .m_Size = size, .m_Usage = usage });
    return true;
}
}  // namespace

bool CreateGpuCuller(GpuCuller& culler, Device& device, const char* shaderDir)
{
    culler = GpuCuller{};
    culler.m_Device = &device;
    for (u32 k = 0; k < CULL_KERNELS; ++k)
    {
        std::vector<u8> spirv;
        std::vector<u8> dxil;
        if (!ReadBlob(shaderDir, KERNEL_NAMES[k], "spv", spirv) || !ReadBlob(shaderDir, KERNEL_NAMES[k], "dxil", dxil))
        {
            DestroyGpuCuller(culler);
            return false;
        }
        const u32 threads = (k == 2) ? 1u : CULL_THREADS;  // CSOffsets is a single thread
        culler.m_Kernels[k] = CreateComputePipeline
        (
            device,
            { .m_DebugName = KERNEL_NAMES[k],
              .m_Entry = KERNEL_NAMES[k],
              .m_Spirv = spirv.data(),
              .m_SpirvSize = static_cast<u32>(spirv.size()),
              .m_Dxil = dxil.data(),
              .m_DxilSize = static_cast<u32>(dxil.size()),
              .m_ReadOnlyStorageBuffers = READ_ONLY_BUFFERS,
              .m_ReadWriteStorageBuffers = READ_WRITE_BUFFERS,
              .m_UniformBuffers = 1,
              .m_ThreadsX = threads,
              .m_ThreadsY = 1,
              .m_ThreadsZ = 1 }
        );
        if (core::IsInvalidHandle(culler.m_Kernels[k]))
        {
            DestroyGpuCuller(culler);
            return false;
        }
    }
    return true;
}

GpuDrivenProbe ProbeGpuDriven(Device& device, const char* shaderDir)
{
    GpuCuller probe;
    if (!CreateGpuCuller(probe, device, shaderDir))
    {
        return { false, false, "compute culling shaders or compute pipelines are not available" };
    }
    DestroyGpuCuller(probe);
    const char* platform = SDL_GetPlatform();
    const bool mobile =
        platform != nullptr && (std::strcmp(platform, "Android") == 0 || std::strcmp(platform, "iOS") == 0 ||
                                std::strcmp(platform, "OpenHarmony") == 0);
    if (mobile)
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
        DestroyBuffer(*culler.m_Device, culler.m_Records);
        DestroyBuffer(*culler.m_Device, culler.m_Meshes);
        DestroyBuffer(*culler.m_Device, culler.m_State);
        DestroyBuffer(*culler.m_Device, culler.m_Visible);
        DestroyBuffer(*culler.m_Device, culler.m_Args);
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
    const bool recreated = Ensure
    (
        device,
        culler.m_Records,
        rows * static_cast<u32>(sizeof(CullRecordGpu)),
        BUFFER_USAGE_COMPUTE_READ,
        "CullRecords"
    );
    culler.m_Rows = rows;
    std::vector<RowRange> full;
    const std::vector<RowRange>* use = &ranges;
    if (recreated || allRows)
    {
        full.push_back({ 0, rows });
        use = &full;
    }
    constexpr u32 PIECE_ROWS = UPLOAD_RING_BYTES / sizeof(CullRecordGpu) / 2;
    for (const RowRange& range : *use)
    {
        for (u32 done = 0; done < range.m_Count; done += PIECE_ROWS)
        {
            const RowRange piece = { range.m_First + done, std::min(PIECE_ROWS, range.m_Count - done) };
            void* target = BeginUploadToBuffer
            (
                device,
                culler.m_Records,
                piece.m_First * static_cast<u32>(sizeof(CullRecordGpu)),
                piece.m_Count * static_cast<u32>(sizeof(CullRecordGpu))
            );
            PackCullRecords(instances, piece, static_cast<CullRecordGpu*>(target));
        }
    }
    if (culler.m_MeshVersion != meshes.m_GeometryVersion)
    {
        PackMeshInfos(meshes, culler.m_MeshStaging);
        culler.m_MeshSlots = static_cast<u32>(culler.m_MeshStaging.size());
        const u32 meshBytes = culler.m_MeshSlots * static_cast<u32>(sizeof(MeshInfoGpu));
        Ensure(device, culler.m_Meshes, meshBytes, BUFFER_USAGE_COMPUTE_READ, "CullMeshes");
        UploadToBuffer(device, culler.m_Meshes, 0, culler.m_MeshStaging.data(), meshBytes);
        culler.m_MeshVersion = meshes.m_GeometryVersion;
    }
    // The outputs: counters per mesh slot, the visible rows (at most one per instance row), one draw per mesh slot.
    Ensure(device, culler.m_State, (culler.m_MeshSlots * 3 + 1) * 4, BUFFER_USAGE_COMPUTE_WRITE, "CullState");
    Ensure
    (
        device,
        culler.m_Visible,
        std::max(rows, 1u) * 4,
        BUFFER_USAGE_COMPUTE_WRITE | BUFFER_USAGE_VERTEX,
        "CullVisible"
    );
    Ensure
    (
        device,
        culler.m_Args,
        std::max(culler.m_MeshSlots, 1u) * ARG_BYTES,
        BUFFER_USAGE_COMPUTE_WRITE | BUFFER_USAGE_INDIRECT,
        "CullArgs"
    );
}

bool RecordGpuCull(GpuCuller& culler, const CullView& view)
{
    PROFILE_ZONE("render::RecordGpuCull");
    Device& device = *culler.m_Device;
    FlushUploads(device);  // the tables must be on the GPU before the compute passes read them
    CullParams params = {};
    std::memcpy(params.m_Planes, view.m_Frustum.m_Planes, sizeof params.m_Planes);
    params.m_InstanceCount = culler.m_Rows;
    params.m_MeshSlots = culler.m_MeshSlots;
    params.m_PassBit = PassBit(view.m_Pass);
    SDL_GPUBuffer* readOnly[READ_ONLY_BUFFERS] = { GetNative(device, culler.m_Records),
                                                   GetNative(device, culler.m_Meshes) };
    SDL_GPUStorageBufferReadWriteBinding readWrite[READ_WRITE_BUFFERS] = {};
    readWrite[0].buffer = GetNative(device, culler.m_State);
    readWrite[1].buffer = GetNative(device, culler.m_Visible);
    readWrite[2].buffer = GetNative(device, culler.m_Args);
    const u32 groups[CULL_KERNELS] = { (culler.m_MeshSlots * 3 + 1 + CULL_THREADS - 1) / CULL_THREADS,
                                       (culler.m_Rows + CULL_THREADS - 1) / CULL_THREADS,
                                       1,
                                       (culler.m_Rows + CULL_THREADS - 1) / CULL_THREADS };
    for (u32 k = 0; k < CULL_KERNELS; ++k)
    {
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(device.m_Command, nullptr, 0, readWrite, READ_WRITE_BUFFERS);
        if (pass == nullptr)
        {
            CORE_LOG_ERROR("render: compute pass failed: %s", SDL_GetError());
            return false;
        }
        SDL_BindGPUComputePipeline(pass, GetNative(device, culler.m_Kernels[k]));
        SDL_BindGPUComputeStorageBuffers(pass, 0, readOnly, READ_ONLY_BUFFERS);
        SDL_PushGPUComputeUniformData(device.m_Command, 0, &params, sizeof params);
        SDL_DispatchGPUCompute(pass, std::max(groups[k], 1u), 1, 1);
        SDL_EndGPUComputePass(pass);
    }
    return true;
}

void QueueGpuCullReadback(GpuCuller& culler, GpuCullRaw& raw)
{
    Device& device = *culler.m_Device;
    QueueBufferReadback(device, culler.m_State, (culler.m_MeshSlots * 3 + 1) * 4, &raw.m_State);
    QueueBufferReadback(device, culler.m_Visible, std::max(culler.m_Rows, 1u) * 4, &raw.m_Visible);
    QueueBufferReadback(device, culler.m_Args, std::max(culler.m_MeshSlots, 1u) * ARG_BYTES, &raw.m_Args);
}

GpuCullReadback DecodeGpuCull(const GpuCuller& culler, const GpuCullRaw& raw)
{
    GpuCullReadback out;
    const u32 slots = culler.m_MeshSlots;
    const u32* state = reinterpret_cast<const u32*>(raw.m_State.data());
    if (raw.m_State.size() >= (slots * 3 + 1) * 4)
    {
        out.m_Counts.assign(state, state + slots);
        out.m_Offsets.assign(state + 2 * slots, state + 3 * slots);
        out.m_Total = state[3 * slots];
    }
    const u32* visible = reinterpret_cast<const u32*>(raw.m_Visible.data());
    out.m_Visible.assign(visible, visible + std::min<size_t>(out.m_Total, raw.m_Visible.size() / 4));
    const SDL_GPUIndexedIndirectDrawCommand* args =
        reinterpret_cast<const SDL_GPUIndexedIndirectDrawCommand*>(raw.m_Args.data());
    for (u32 m = 0; m < slots && (m + 1) * ARG_BYTES <= raw.m_Args.size(); ++m)
    {
        out.m_ArgsInstanceCount.push_back(args[m].num_instances);
        out.m_ArgsFirstInstance.push_back(args[m].first_instance);
    }
    return out;
}
}  // namespace render
