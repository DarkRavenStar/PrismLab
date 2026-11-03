// source/render/gpu_cull.h
// GPU-driven culling: four compute kernels (shaders/cull.hlsl) cull the instance table on the GPU, compact the
// visible rows per mesh and write one indexed indirect draw per mesh slot, so the CPU never sees the visible set. It is the
// capability tier: the CPU path (cull.h) stays the default, and the same visible set comes out of both (tested).
//
// What SDL GPU can express here, and what it cannot (details in BENCHMARKS.md, "GPU-driven tier"):
//   * compute pipelines, read-write storage buffers, 32-bit atomics: yes (all four kernels);
//   * indirect indexed draws, several per call (`draw_count` consecutive commands): yes, but the STRING_COUNT comes from the CPU
//     (no count buffer): a mesh nobody sees is a draw with 0 instances, so the draw count is the number of mesh slots;
//   * a non-zero `first_instance` in the indirect command: used to point each draw at its bucket of the visible list; needs
//     drawIndirectFirstInstance on Vulkan (universal on desktop, not on every mobile driver);
//   * draw ID, mesh shaders, per-draw push constants, bindless descriptor tables, GPU timestamps: no. Those need the native
//     native Vulkan backend (descriptor-indexed bindless, vkCmdDrawIndexedIndirectCount, timestamp queries).
//   * the order inside a mesh bucket is not deterministic (atomics), and the CPU sort by material and depth is lost.
#pragma once

#include <vector>

#include <core/BasicTypes.h>

#include "cull.h"
#include "device.h"
#include "scene.h"

namespace render
{
constexpr u32 CULL_THREADS = 64;  // threads per group in cull.hlsl
constexpr u32 CULL_KERNELS = 4;

// Which culling path a frame uses. AUTO = the GPU path only when the probe recommends it and the scene is big enough to pay
// for it (GPU_CULL_MIN_INSTANCES, from BENCHMARKS.md); the CPU path is the default everywhere and the only one on mobile.
enum class CullMode : u8
{
    CPU,
    GPU,
    AUTO,
};

constexpr u32 GPU_CULL_MIN_INSTANCES = 30000;  // measured crossover, see BENCHMARKS.md

struct GpuDrivenProbe
{
    bool m_Supported = false;  // the compute pipelines were created on this device
    bool m_Recommended = false;  // supported and not a mobile platform: AUTO may pick it
    const char* m_Reason = "";
};

struct GpuCuller
{
    Device* m_Device = nullptr;
    ComputePipelineHandle m_Kernels[CULL_KERNELS];  // reset, count, offsets, scatter
    BufferHandle m_Records;  // CullRecordGpu per instance row
    BufferHandle m_Meshes;  // MeshInfoGpu per mesh slot
    BufferHandle m_State;  // counts, cursors, offsets per mesh slot + total
    BufferHandle m_Visible;  // visible instance rows, grouped per mesh
    BufferHandle m_Args;  // one SDL_GPUIndexedIndirectDrawCommand per mesh slot
    u32 m_RecordCapacity = 0;  // rows
    u32 m_MeshSlots = 0;
    u32 m_Rows = 0;  // rows uploaded
    std::vector<MeshInfoGpu> m_MeshStaging;
    u32 m_MeshVersion = 0xffffffffu;
};

// Loads cull.CS*.{spv,dxil} from `shaderDir` and creates the four pipelines. False (nothing created) when the blobs or the
// pipelines are missing: the capability probe uses this.
bool CreateGpuCuller(GpuCuller& culler, Device& device, const char* shaderDir);
// Capability probe: tries to create the compute pipelines. Mobile platforms (Android, OpenHarmony, iOS) are never recommended: the
// CPU path is the default there until the GPU path is measured on a device (untested on mobile).
GpuDrivenProbe ProbeGpuDriven(Device& device, const char* shaderDir);
void DestroyGpuCuller(GpuCuller& culler);

// Uploads the cull records of `ranges` (all rows when `allRows`) and the mesh infos, growing the GPU buffers as needed. Needs
// a frame (BeginFrame). `meshVersion` is MeshTable::m_GeometryVersion.
void UploadCullTables
(
    GpuCuller& culler,
    const MeshTable& meshes,
    const InstanceTable& instances,
    bool allRows,
    const std::vector<RowRange>& ranges
);

// Records the four compute passes into the frame's command buffer: after them m_Visible / m_Args / m_State hold the result.
bool RecordGpuCull(GpuCuller& culler, const CullView& view);

// What a readback of the result contains (tests, statistics).
struct GpuCullReadback
{
    std::vector<u32> m_Counts;  // per mesh slot
    std::vector<u32> m_Offsets;  // per mesh slot
    u32 m_Total = 0;
    std::vector<u32> m_Visible;  // rows, grouped per mesh at m_Offsets
    std::vector<u32> m_ArgsInstanceCount;
    std::vector<u32> m_ArgsFirstInstance;
};
// Queues the readbacks; the data arrives in `raw` after EndFrame, DecodeGpuCull turns it into a GpuCullReadback.
struct GpuCullRaw
{
    std::vector<u8> m_State;
    std::vector<u8> m_Visible;
    std::vector<u8> m_Args;
};
void QueueGpuCullReadback(GpuCuller& culler, GpuCullRaw& raw);
GpuCullReadback DecodeGpuCull(const GpuCuller& culler, const GpuCullRaw& raw);
}  // namespace render
