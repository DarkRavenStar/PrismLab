// source/render/framegraph/FrameGraphExecutor.h
// Executes a compiled FrameGraph on the SDL GPU Device: pool slots become GPU textures (created and recreated as the pool
// asks), every compiled render pass becomes one SDL render pass with the planned load / store ops, and the declared passes
// merged into it record their draws in order. Readback passes name the texture the caller copies out after the frame
// (Device EndFrame). The frame's command buffer must already exist (BeginFrame) and uploads must be flushed.
#pragma once

#include <vector>

#include <core/BasicTypes.h>

#include "../Device.h"
#include "FrameGraph.h"

namespace render
{
// The GPU textures of the pool slots, parallel to FrameGraphPool::m_Slots.
struct FrameGraphGpuPool
{
    std::vector<TextureHandle> m_Textures;
    std::vector<FrameGraphTextureDesc> m_Descs;  // what each texture was created for
    std::vector<std::string> m_DebugNames;  // keeps the names alive
};

struct FrameGraphExecuteResult
{
    bool m_Ok = false;
    TextureHandle m_ReadbackTexture;  // the texture of the last readback pass, null when there was none
};

// Imported textures carry their handle in FrameGraphTextureRecord::m_UserData.
u64 PackTextureHandle(TextureHandle handle);
TextureHandle UnpackTextureHandle(u64 userData);

FrameGraphExecuteResult ExecuteFrameGraph
(
    const FrameGraph& graph,
    FrameGraphPool& pool,
    FrameGraphGpuPool& gpuPool,
    Device& device
);
// TrimPool, then destroys the GPU textures of the released slots.
void TrimGpuPool(FrameGraphPool& pool, FrameGraphGpuPool& gpuPool, Device& device);
void DestroyGpuPool(FrameGraphGpuPool& gpuPool, Device& device);
}  // namespace render
