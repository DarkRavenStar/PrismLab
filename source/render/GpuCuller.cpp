// source/render/GpuCuller.cpp
// GPU frustum and Hi-Z occlusion culling and compaction on compute (both backends), with compacted draws and a GPU-written
// draw count.
#include "GpuCuller.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <SDL3/SDL.h>
#include <core/Log.h>
#include <profile/Profile.h>

#include "BufferGrowth.h"

namespace render
{
namespace
{
constexpr u32 MIN_BUFFER_BYTES = 256;
constexpr u32 DRAW_ARGUMENTS_BYTES = sizeof(DrawIndexedArguments);
constexpr u32 READ_ONLY_BUFFER_COUNT = 2;  // records, meshes
constexpr u32 READ_WRITE_BUFFER_COUNT = 4;  // state, visible, args, history
constexpr u32 HIZ_THREAD_GROUP_SIZE = 8;  // Hiz.hlsl: 8 x 8 threads per group

struct LevelParameters
{
    u32 m_SourceWidth;
    u32 m_SourceHeight;
    u32 m_DestinationWidth;
    u32 m_DestinationHeight;
};

const char* const KERNEL_NAMES[CULL_KERNEL_COUNT] = { "CSReset", "CSCount", "CSOffsets", "CSScatter", "CSHistory" };
constexpr u32 KERNEL_OFFSETS = 2;  // index of CSOffsets (a single thread)
constexpr u32 KERNEL_HISTORY = 4;

bool ReadBlob(const char* directory, const char* stem, const char* kernel, const char* extension, std::vector<u8>& out)
{
    char path[512];
    std::snprintf(path, sizeof path, "%s/%s.%s.%s", directory, stem, kernel, extension);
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

// Makes `handle` a buffer of at least `bytes` (grown by half, BufferGrowth.h); the culler keeps no capacity of its own, so
// the current size comes from the buffer record.
BufferGrowth EnsureBuffer(Device& device, BufferHandle& handle, u64 bytes, u32 usage, const char* name)
{
    const BufferResource* current = core::FindHandlePoolItem(device.m_Buffers, handle);
    u32 capacity = current != nullptr ? current->m_Size : 0;
    return GrowBuffer(device, handle, capacity, bytes, usage, name);
}

u32 StateWords(const GpuCuller& culler)
{
    return culler.m_MeshSlotCount * 3 + CULL_STATE_EXTRA_WORDS;
}

// False when one of the three could not be grown.
bool EnsureOutputs(GpuCuller& culler, GpuCullOutputs& outputs, u32 rows, const char* suffix)
{
    Device& device = *culler.m_Device;
    char name[48];
    std::snprintf(name, sizeof name, "CullState%s", suffix);
    // The state is also the count buffer of the indirect-count draw.
    const BufferGrowth state = EnsureBuffer
    (
        device,
        outputs.m_State,
        static_cast<u64>(StateWords(culler)) * 4,
        BUFFER_USAGE_COMPUTE_WRITE | BUFFER_USAGE_INDIRECT,
        name
    );
    std::snprintf(name, sizeof name, "CullVisible%s", suffix);
    const BufferGrowth visible = EnsureBuffer
    (
        device,
        outputs.m_VisibleRows,
        static_cast<u64>(std::max(rows, 1u)) * 4,
        BUFFER_USAGE_COMPUTE_WRITE | BUFFER_USAGE_VERTEX,
        name
    );
    std::snprintf(name, sizeof name, "CullArgs%s", suffix);
    const BufferGrowth arguments = EnsureBuffer
    (
        device,
        outputs.m_DrawArguments,
        static_cast<u64>(std::max(culler.m_MeshSlotCount, 1u)) * DRAW_ARGUMENTS_BYTES,
        BUFFER_USAGE_COMPUTE_WRITE | BUFFER_USAGE_INDIRECT,
        name
    );
    return state != BufferGrowth::FAILED && visible != BufferGrowth::FAILED && arguments != BufferGrowth::FAILED;
}

void DestroyOutputs(Device& device, GpuCullOutputs& outputs)
{
    DestroyBuffer(device, outputs.m_State);
    DestroyBuffer(device, outputs.m_VisibleRows);
    DestroyBuffer(device, outputs.m_DrawArguments);
}

// Fills the 12 pyramid sampler slots: the frame's levels, the dummy texture where there is none.
void FillPyramidBindings(const GpuCuller& culler, const GpuCullPyramid* pyramid, TextureHandle (&bindings)[HIZ_MAX_LEVELS])
{
    const Device& device = *culler.m_Device;
    for (u32 level = 0; level < HIZ_MAX_LEVELS; ++level)
    {
        const bool hasLevel = pyramid != nullptr && level < pyramid->m_LevelCount &&
                              core::FindHandlePoolItem(device.m_Textures, pyramid->m_Levels[level]) != nullptr;
        bindings[level] = hasLevel ? pyramid->m_Levels[level] : culler.m_DummyLevel;
    }
}

// Records one compute pass per listed kernel over the culler's resources.
bool RecordKernels(
    GpuCuller& culler,
    const CullView& view,
    GpuCullPhase phase,
    const GpuCullPyramid* pyramid,
    const GpuCullOutputs& outputs,
    const u32* kernels,
    u32 kernelCount
)
{
    Device& device = *culler.m_Device;
    GpuCullParameters parameters = {};
    parameters.m_DepthBias = HIZ_DEPTH_BIAS;
    std::memcpy(parameters.m_Planes, view.m_Frustum.m_Planes, sizeof parameters.m_Planes);
    std::memcpy
    (
        parameters.m_ViewProjectionRows,
        view.m_ViewProjection.m_Values,
        sizeof parameters.m_ViewProjectionRows
    );
    parameters.m_InstanceCount = culler.m_RowCount;
    parameters.m_MeshSlotCount = culler.m_MeshSlotCount;
    parameters.m_PassBit = PassBit(view.m_Pass);
    parameters.m_Mode = static_cast<u32>(phase);
    if (pyramid != nullptr)
    {
        parameters.m_DepthWidth = pyramid->m_DepthWidth;
        parameters.m_DepthHeight = pyramid->m_DepthHeight;
        parameters.m_LevelCount = pyramid->m_LevelCount;
        parameters.m_DepthBias = pyramid->m_DepthBias;
    }
    const BufferHandle readOnly[READ_ONLY_BUFFER_COUNT] = { culler.m_CullRecords, culler.m_MeshRecords };
    const BufferHandle readWrite[READ_WRITE_BUFFER_COUNT] = { outputs.m_State,
                                                              outputs.m_VisibleRows,
                                                              outputs.m_DrawArguments,
                                                              culler.m_History };
    TextureHandle levelBindings[HIZ_MAX_LEVELS];
    FillPyramidBindings(culler, pyramid, levelBindings);
    const u32 rowGroups = (culler.m_RowCount + CULL_THREADS_PER_GROUP - 1) / CULL_THREADS_PER_GROUP;
    const u32 resetGroups = (StateWords(culler) + CULL_THREADS_PER_GROUP - 1) / CULL_THREADS_PER_GROUP;
    // Native Vulkan with the async-compute tier: a phase that reads no pyramid of this frame (frustum only, occlusion phase 1)
    // goes to the compute queue, and the draws that read its result wait for it through a timeline semaphore (Ubisoft's GPU
    // instance renderer culls on the async queue the same way). Phase 2 and the history kernel read the pyramid the graphics
    // queue has just built: they stay on the graphics queue. Without the tier both calls do nothing.
    const bool isAsync = pyramid == nullptr;
    if (isAsync)
    {
        BeginAsyncCompute(device);
    }
    PushDebugGroup(device, "GpuCull");
    bool isRecorded = true;
    for (u32 index = 0; index < kernelCount && isRecorded; ++index)
    {
        const u32 k = kernels[index];
        const u32 groups = k == 0 ? resetGroups : (k == KERNEL_OFFSETS ? 1u : rowGroups);
        isRecorded = BeginComputePass(device, readWrite, READ_WRITE_BUFFER_COUNT);
        if (!isRecorded)
        {
            break;
        }
        BindComputePipeline(device, culler.m_Kernels[k]);
        BindComputeTextures(device, 0, levelBindings, HIZ_MAX_LEVELS);
        BindComputeStorageBuffers(device, 0, readOnly, READ_ONLY_BUFFER_COUNT);
        PushComputeUniforms(device, 0, &parameters, sizeof parameters);
        Dispatch(device, std::max(groups, 1u), 1, 1);
        EndComputePass(device);
    }
    PopDebugGroup(device);
    if (isAsync)
    {
        EndAsyncCompute(device);
    }
    return isRecorded;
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
        if (!ReadBlob(shaderDir, "Cull", KERNEL_NAMES[k], "spv", spirv) ||
            !ReadBlob(shaderDir, "Cull", KERNEL_NAMES[k], "dxil", dxil))
        {
            DestroyGpuCuller(culler);
            return false;
        }
        const u32 threads = (k == KERNEL_OFFSETS) ? 1u : CULL_THREADS_PER_GROUP;  // CSOffsets is a single thread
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
              .m_SamplerCount = HIZ_MAX_LEVELS,
              .m_UniformBufferCount = 1,
              .m_ThreadCountX = threads,
              .m_ThreadCountY = 1,
              .m_ThreadCountZ = 1 }
        );
        if (core::IsNullHandle(culler.m_Kernels[k]))
        {
            DestroyGpuCuller(culler);
            return false;
        }
    }
    {
        std::vector<u8> spirv;
        std::vector<u8> dxil;
        if (!ReadBlob(shaderDir, "Hiz", "CSBuildLevel", "spv", spirv) ||
            !ReadBlob(shaderDir, "Hiz", "CSBuildLevel", "dxil", dxil))
        {
            DestroyGpuCuller(culler);
            return false;
        }
        culler.m_HizKernel = CreateComputePipeline
        (
            device,
            { .m_DebugName = "HizBuildLevel",
              .m_EntryPoint = "CSBuildLevel",
              .m_Spirv = spirv.data(),
              .m_SpirvSize = static_cast<u32>(spirv.size()),
              .m_Dxil = dxil.data(),
              .m_DxilSize = static_cast<u32>(dxil.size()),
              .m_SamplerCount = 1,
              .m_ReadWriteStorageTextureCount = 1,
              .m_UniformBufferCount = 1,
              .m_ThreadCountX = HIZ_THREAD_GROUP_SIZE,
              .m_ThreadCountY = HIZ_THREAD_GROUP_SIZE,
              .m_ThreadCountZ = 1 }
        );
        culler.m_DummyLevel = CreateTexture
        (
            device,
            { .m_DebugName = "HizDummy", .m_Width = 1, .m_Height = 1, .m_Format = TextureFormat::R32F, .m_IsComputeWritable = true }
        );
        if (core::IsNullHandle(culler.m_HizKernel) || core::IsNullHandle(culler.m_DummyLevel))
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
        DestroyComputePipeline(*culler.m_Device, culler.m_HizKernel);
        DestroyTexture(*culler.m_Device, culler.m_DummyLevel);
        DestroyBuffer(*culler.m_Device, culler.m_CullRecords);
        DestroyBuffer(*culler.m_Device, culler.m_MeshRecords);
        DestroyBuffer(*culler.m_Device, culler.m_History);
        for (GpuCullOutputs& outputs : culler.m_Outputs)
        {
            DestroyOutputs(*culler.m_Device, outputs);
        }
    }
    culler = GpuCuller{};
}

bool UploadCullTables(
    GpuCuller& culler,
    const MeshTable& meshes,
    const InstanceTable& instances,
    bool allRows,
    const std::vector<RowRange>& ranges,
    bool needsSecondPhase
)
{
    PROFILE_ZONE("render::UploadCullTables");
    Device& device = *culler.m_Device;
    const u32 rows = InstanceRowCount(instances);
    // In u64: the byte size of the rows can pass 4 GiB, which wrapped in u32 while the uploads below used full offsets.
    const BufferGrowth growth = EnsureBuffer
    (
        device,
        culler.m_CullRecords,
        static_cast<u64>(rows) * sizeof(CullRecordGpu),
        BUFFER_USAGE_COMPUTE_READ,
        "CullRecords"
    );
    if (growth == BufferGrowth::FAILED)
    {
        return false;
    }
    const bool recreated = growth == BufferGrowth::RECREATED;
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
        const u64 meshBytes = static_cast<u64>(culler.m_MeshSlotCount) * sizeof(MeshRecordGpu);
        if (EnsureBuffer(device, culler.m_MeshRecords, meshBytes, BUFFER_USAGE_COMPUTE_READ, "CullMeshes") == BufferGrowth::FAILED)
        {
            return false;
        }
        UploadToBuffer(device, culler.m_MeshRecords, 0, culler.m_MeshStaging.data(), static_cast<u32>(meshBytes));
        culler.m_MeshVersion = meshes.m_GeometryVersion;
    }
    // The outputs: counters per mesh slot, the visible rows (at most one per instance row), one draw per mesh slot.
    if (!EnsureOutputs(culler, culler.m_Outputs[0], rows, ""))
    {
        return false;
    }
    if (needsSecondPhase)
    {
        if (!EnsureOutputs(culler, culler.m_Outputs[1], rows, "Phase2"))
        {
            return false;
        }
        const u64 historyBytes = static_cast<u64>(std::max(rows, 1u)) * 4;
        const BufferGrowth historyGrowth =
            EnsureBuffer(device, culler.m_History, historyBytes, BUFFER_USAGE_COMPUTE_WRITE, "CullHistory");
        if (historyGrowth == BufferGrowth::FAILED)
        {
            return false;
        }
        if (historyGrowth == BufferGrowth::RECREATED)
        {
            // A new buffer is undefined memory: nothing was drawn "last frame". The record exists: GrowBuffer just made it.
            const std::vector<u8> zeros(core::FindHandlePoolItem(device.m_Buffers, culler.m_History)->m_Size, 0);
            UploadToBuffer(device, culler.m_History, 0, zeros.data(), static_cast<u32>(zeros.size()));
        }
    }
    else if (core::IsNullHandle(culler.m_History))
    {
        // The kernels bind the history in every mode: a small zeroed one when occlusion was never asked for.
        if (EnsureBuffer(device, culler.m_History, MIN_BUFFER_BYTES, BUFFER_USAGE_COMPUTE_WRITE, "CullHistory") == BufferGrowth::FAILED)
        {
            return false;
        }
        const std::vector<u8> zeros(MIN_BUFFER_BYTES, 0);
        UploadToBuffer(device, culler.m_History, 0, zeros.data(), MIN_BUFFER_BYTES);
    }
    return true;
}

bool RecordGpuCullPhase(GpuCuller& culler, const CullView& view, GpuCullPhase phase, const GpuCullPyramid* pyramid)
{
    PROFILE_ZONE("render::RecordGpuCullPhase");
    const u32 kernels[CULL_PHASE_KERNEL_COUNT] = { 0, 1, KERNEL_OFFSETS, 3 };
    const GpuCullOutputs& outputs = culler.m_Outputs[phase == GpuCullPhase::OCCLUSION_PHASE_2 ? 1 : 0];
    return RecordKernels(culler, view, phase, pyramid, outputs, kernels, CULL_PHASE_KERNEL_COUNT);
}

bool RecordGpuCullHistory(GpuCuller& culler, const CullView& view, const GpuCullPyramid& pyramid)
{
    PROFILE_ZONE("render::RecordGpuCullHistory");
    const u32 kernels[1] = { KERNEL_HISTORY };
    return RecordKernels(culler, view, GpuCullPhase::OCCLUSION_PHASE_2, &pyramid, culler.m_Outputs[1], kernels, 1);
}

bool RecordHizLevel(
    GpuCuller& culler,
    TextureHandle source,
    u32 sourceWidth,
    u32 sourceHeight,
    TextureHandle destination,
    u32 destinationWidth,
    u32 destinationHeight
)
{
    PROFILE_ZONE("render::RecordHizLevel");
    Device& device = *culler.m_Device;
    if (core::FindHandlePoolItem(device.m_Textures, source) == nullptr ||
        core::FindHandlePoolItem(device.m_Textures, destination) == nullptr)
    {
        return false;
    }
    if (!BeginComputePass(device, &destination, 1, nullptr, 0))
    {
        CORE_LOG_ERROR("render: Hi-Z compute pass failed");
        return false;
    }
    const LevelParameters parameters = { sourceWidth, sourceHeight, destinationWidth, destinationHeight };
    BindComputePipeline(device, culler.m_HizKernel);
    BindComputeTextures(device, 0, &source, 1);
    PushComputeUniforms(device, 0, &parameters, sizeof parameters);
    Dispatch
    (
        device,
        (destinationWidth + HIZ_THREAD_GROUP_SIZE - 1) / HIZ_THREAD_GROUP_SIZE,
        (destinationHeight + HIZ_THREAD_GROUP_SIZE - 1) / HIZ_THREAD_GROUP_SIZE,
        1
    );
    EndComputePass(device);
    return true;
}

bool RecordGpuCull(GpuCuller& culler, const CullView& view)
{
    FlushUploads(*culler.m_Device);  // the tables must be on the GPU before the compute passes read them
    return RecordGpuCullPhase(culler, view, GpuCullPhase::FRUSTUM_ONLY, nullptr);
}

u32 GpuCullDrawCountOffset(const GpuCuller& culler)
{
    return (culler.m_MeshSlotCount * 3 + 3) * 4;
}

void QueueGpuCullReadback(GpuCuller& culler, GpuCullReadbackBytes& raw, u32 outputSet)
{
    Device& device = *culler.m_Device;
    const GpuCullOutputs& outputs = culler.m_Outputs[outputSet];
    QueueBufferReadback(device, outputs.m_State, StateWords(culler) * 4, &raw.m_State);
    QueueBufferReadback(device, outputs.m_VisibleRows, std::max(culler.m_RowCount, 1u) * 4, &raw.m_Visible);
    QueueBufferReadback
    (
        device,
        outputs.m_DrawArguments,
        std::max(culler.m_MeshSlotCount, 1u) * DRAW_ARGUMENTS_BYTES,
        &raw.m_DrawArguments
    );
}

void QueueHistoryReadback(GpuCuller& culler, std::vector<u8>* destination)
{
    QueueBufferReadback(*culler.m_Device, culler.m_History, std::max(culler.m_RowCount, 1u) * 4, destination);
}

GpuCullReadback DecodeGpuCull(const GpuCuller& culler, const GpuCullReadbackBytes& raw)
{
    GpuCullReadback out;
    const u32 slots = culler.m_MeshSlotCount;
    const u32* state = reinterpret_cast<const u32*>(raw.m_State.data());
    if (raw.m_State.size() >= StateWords(culler) * 4)
    {
        out.m_Counts.assign(state, state + slots);
        out.m_Offsets.assign(state + 2 * slots, state + 3 * slots);
        out.m_Total = state[3 * slots];
        out.m_FrustumCount = state[3 * slots + 1];
        out.m_NotOccludedCount = state[3 * slots + 2];
        out.m_DrawCount = state[3 * slots + 3];
    }
    const u32* visible = reinterpret_cast<const u32*>(raw.m_Visible.data());
    out.m_Visible.assign(visible, visible + std::min<size_t>(out.m_Total, raw.m_Visible.size() / 4));
    // The draws are compacted: the k-th draw belongs to the k-th mesh slot with visible instances; the per-slot view the
    // tests compare is rebuilt from the counters (an empty slot draws nothing and starts at its offset).
    const u32 drawCapacity = static_cast<u32>(raw.m_DrawArguments.size() / DRAW_ARGUMENTS_BYTES);
    std::vector<DrawIndexedArguments> drawArguments(drawCapacity);
    if (drawCapacity > 0)
    {
        std::memcpy(drawArguments.data(), raw.m_DrawArguments.data(), drawCapacity * DRAW_ARGUMENTS_BYTES);
    }
    u32 nextDraw = 0;
    for (u32 m = 0; m < slots && m < out.m_Counts.size(); ++m)
    {
        if (out.m_Counts[m] > 0 && nextDraw < drawCapacity && drawArguments[nextDraw].m_IndexCount > 0)
        {
            out.m_DrawInstanceCounts.push_back(drawArguments[nextDraw].m_InstanceCount);
            out.m_DrawFirstInstances.push_back(drawArguments[nextDraw].m_FirstInstance);
            ++nextDraw;
            continue;
        }
        out.m_DrawInstanceCounts.push_back(0);
        out.m_DrawFirstInstances.push_back(out.m_Offsets[m]);
    }
    for (u32 d = out.m_DrawCount; d < std::min(slots, drawCapacity); ++d)
    {
        out.m_AreTrailingDrawsEmpty = out.m_AreTrailingDrawsEmpty && drawArguments[d].m_InstanceCount == 0;
    }
    return out;
}
}  // namespace render
