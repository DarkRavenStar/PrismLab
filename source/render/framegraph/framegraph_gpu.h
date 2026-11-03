// source/render/framegraph/framegraph_gpu.h
// Executes a compiled FrameGraph on the SDL GPU Device: pool slots become GPU textures (created and recreated as the pool
// asks), every compiled render pass becomes one SDL render pass with the planned load / store ops, and the declared passes
// merged into it record their draws in order. Readback passes name the texture the caller copies out after the frame
// (Device EndFrame). The frame's command buffer must already exist (BeginFrame) and uploads must be flushed.
#pragma once

#include <vector>

#include <core/BasicTypes.h>

#include "../device.h"
#include "framegraph.h"

namespace render
{
// The GPU textures of the pool slots, parallel to FgPool::m_Slots.
struct FgGpuPool
{
    std::vector<TextureHandle> m_Textures;
    std::vector<FgTextureDesc> m_Descs;  // what each texture was created for
    std::vector<std::string> m_Names;  // keeps the names alive
};

struct FgExecuteResult
{
    bool m_Ok = false;
    TextureHandle m_ReadbackTexture;  // the texture of the last readback pass, null when there was none
};

// Imported textures carry their handle in FgTextureRecord::m_UserData.
u64 FgPackTexture(TextureHandle handle);
TextureHandle FgUnpackTexture(u64 userData);

FgExecuteResult FgExecute(const FrameGraph& graph, FgPool& pool, FgGpuPool& gpuPool, Device& device);
// FgTrimPool, then destroys the GPU textures of the released slots.
void FgTrimGpuPool(FgPool& pool, FgGpuPool& gpuPool, Device& device);
void FgDestroyGpuPool(FgGpuPool& gpuPool, Device& device);
}  // namespace render
