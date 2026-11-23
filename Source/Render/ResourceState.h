// Source/Render/ResourceState.h
// The state a GPU resource is in between two pieces of GPU work: which pipeline stages touch it, how (read or write, through
// which path) and, for a texture, the memory layout it must be in. A barrier is the move from one state to the next.
//
// Why a state of our own: the frame graph (FrameGraph/FrameGraph.h) plans the barriers of a frame without any GPU header, and
// the Device (Device.h) records them on a backend. Both read these three plain values. The names follow Vulkan's
// synchronization2 vocabulary (VkPipelineStageFlagBits2, VkAccessFlagBits2, VkImageLayout), cut down to what the renderer
// uses, so a reader who knows Vulkan, Direct3D 12 enhanced barriers or reference engine's RenderingDeviceGraph recognises every value.
//
// Example: the depth buffer after the depth prepass, before the Hi-Z build samples it in a compute shader:
//   before { EARLY_FRAGMENT_TESTS | LATE_FRAGMENT_TESTS, DEPTH_ATTACHMENT_READ | DEPTH_ATTACHMENT_WRITE, DEPTH_ATTACHMENT }
//   after  { COMPUTE_SHADER, SHADER_SAMPLED_READ, SHADER_READ }
// The Vulkan backend turns that into one VkImageMemoryBarrier2 (Vulkan/VulkanCommands.cpp, RecordVulkanTransitions).
//
// The flag enums print as "A | B" in the Visual Studio, GDB and LLDB debuggers, so a row of states reads as text.
#pragma once

#include "Core/BasicTypes.h"

namespace render
{
// Where in the pipeline the work that touches a resource runs. ALL_COMMANDS is the conservative "anything": a resource that
// enters the frame from outside the plan waits for everything recorded before it.
enum class PipelineStageFlags : u32
{
    NONE = 0,
    DRAW_INDIRECT = 1u << 0,  // indirect argument reads, of draws and dispatches
    VERTEX_INPUT = 1u << 1,  // vertex and index buffer reads
    VERTEX_SHADER = 1u << 2,
    FRAGMENT_SHADER = 1u << 3,
    EARLY_FRAGMENT_TESTS = 1u << 4,  // depth test before shading
    LATE_FRAGMENT_TESTS = 1u << 5,  // depth test and write after shading
    COLOR_ATTACHMENT_OUTPUT = 1u << 6,  // colour writes and blending
    COMPUTE_SHADER = 1u << 7,
    COPY = 1u << 8,  // copies between buffers and textures
    ALL_COMMANDS = 1u << 9,
};

// How the work touches the resource. The *_WRITE values make a later use wait for the data; the *_READ values only make a
// later write wait for the read to finish.
enum class AccessFlags : u32
{
    NONE = 0,
    INDIRECT_COMMAND_READ = 1u << 0,
    INDEX_READ = 1u << 1,
    VERTEX_ATTRIBUTE_READ = 1u << 2,
    UNIFORM_READ = 1u << 3,
    SHADER_SAMPLED_READ = 1u << 4,
    SHADER_STORAGE_READ = 1u << 5,
    SHADER_STORAGE_WRITE = 1u << 6,
    COLOR_ATTACHMENT_READ = 1u << 7,
    COLOR_ATTACHMENT_WRITE = 1u << 8,
    DEPTH_ATTACHMENT_READ = 1u << 9,
    DEPTH_ATTACHMENT_WRITE = 1u << 10,
    TRANSFER_READ = 1u << 11,
    TRANSFER_WRITE = 1u << 12,
    MEMORY_READ = 1u << 13,  // any read (used for resources entering or leaving the plan)
    MEMORY_WRITE = 1u << 14,  // any write
};

// The memory arrangement a texture must be in for a use. Buffers have no layout (UNDEFINED).
enum class TextureLayout : u8
{
    UNDEFINED,  // contents not needed: as the "before" of a transition, the old pixels are discarded
    EXTERNAL,  // the layout the backend keeps the texture in outside the plan (Vulkan: the texture's resting layout)
    COLOR_ATTACHMENT,
    DEPTH_ATTACHMENT,
    SHADER_READ,  // sampled by a shader (Vulkan: GENERAL for a compute-writable texture, which is sampled and stored alike)
    STORAGE,  // read and written as a storage image (Vulkan: GENERAL)
    TRANSFER_SOURCE,
    TRANSFER_DESTINATION,
};

struct ResourceState
{
    PipelineStageFlags m_Stages = PipelineStageFlags::NONE;
    AccessFlags m_Access = AccessFlags::NONE;
    TextureLayout m_Layout = TextureLayout::UNDEFINED;
};

inline constexpr PipelineStageFlags operator|(PipelineStageFlags left, PipelineStageFlags right)
{
    return static_cast<PipelineStageFlags>(static_cast<u32>(left) | static_cast<u32>(right));
}

inline constexpr AccessFlags operator|(AccessFlags left, AccessFlags right)
{
    return static_cast<AccessFlags>(static_cast<u32>(left) | static_cast<u32>(right));
}

inline constexpr bool HasFlag(PipelineStageFlags flags, PipelineStageFlags wanted)
{
    return (static_cast<u32>(flags) & static_cast<u32>(wanted)) != 0;
}

inline constexpr bool HasFlag(AccessFlags flags, AccessFlags wanted)
{
    return (static_cast<u32>(flags) & static_cast<u32>(wanted)) != 0;
}

// Every access that writes memory: a later use of a resource whose last access had one of these must wait for the data.
inline constexpr AccessFlags WRITE_ACCESS_FLAGS = AccessFlags::SHADER_STORAGE_WRITE | AccessFlags::COLOR_ATTACHMENT_WRITE |
                                                  AccessFlags::DEPTH_ATTACHMENT_WRITE | AccessFlags::TRANSFER_WRITE |
                                                  AccessFlags::MEMORY_WRITE;

inline constexpr bool HasWriteAccess(AccessFlags access)
{
    return HasFlag(access, WRITE_ACCESS_FLAGS);
}

inline constexpr bool operator==(const ResourceState& left, const ResourceState& right)
{
    return left.m_Stages == right.m_Stages && left.m_Access == right.m_Access && left.m_Layout == right.m_Layout;
}

const char* TextureLayoutName(TextureLayout layout);
}  // namespace render
