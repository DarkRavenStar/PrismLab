// source/render/ParticleSystem.cpp
// GPU particles on SDL GPU compute and one indirect indexed draw; see ParticleSystem.h.
#include "ParticleSystem.h"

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
constexpr u32 READ_WRITE_BUFFER_COUNT = 4;  // particles, alive list, counter, draw arguments
const char* const KERNEL_NAMES[PARTICLE_KERNEL_COUNT] = { "CSReset", "CSSimulate", "CSDrawArguments" };

struct SimulationParameters
{
    f32 m_Emitter[4];
    f32 m_GravityDelta[4];
    f32 m_Spawn[4];
    u32 m_ParticleCount;
    u32 m_Tick;
    u32 m_Padding[2];
};
static_assert(sizeof(SimulationParameters) == 64);

struct DrawConstants
{
    core::Mat4 m_ViewProjection;
    f32 m_CameraRight[4];
    f32 m_CameraUp[4];
};
static_assert(sizeof(DrawConstants) == 96);

bool ReadBlob(const char* directory, const char* entry, const char* extension, std::vector<u8>& out)
{
    char path[512];
    std::snprintf(path, sizeof path, "%s/particles.%s.%s", directory, entry, extension);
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
    u32 storageBufferCount,
    u32 uniformBufferCount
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
          .m_StorageBufferCount = storageBufferCount,
          .m_UniformBufferCount = uniformBufferCount }
    );
}
}  // namespace

bool CreateParticles(ParticleSystem& system, Device& device, const ParticleDesc& desc, const char* shaderDirectory)
{
    system = ParticleSystem{};
    system.m_Device = &device;
    system.m_Desc = desc;
    for (u32 k = 0; k < PARTICLE_KERNEL_COUNT; ++k)
    {
        std::vector<u8> spirv;
        std::vector<u8> dxil;
        if (!ReadBlob(shaderDirectory, KERNEL_NAMES[k], "spv", spirv) ||
            !ReadBlob(shaderDirectory, KERNEL_NAMES[k], "dxil", dxil))
        {
            DestroyParticles(system);
            return false;
        }
        system.m_Kernels[k] = CreateComputePipeline
        (
            device,
            { .m_DebugName = KERNEL_NAMES[k],
              .m_EntryPoint = KERNEL_NAMES[k],
              .m_Spirv = spirv.data(),
              .m_SpirvSize = static_cast<u32>(spirv.size()),
              .m_Dxil = dxil.data(),
              .m_DxilSize = static_cast<u32>(dxil.size()),
              .m_ReadOnlyStorageBufferCount = 0,
              .m_ReadWriteStorageBufferCount = READ_WRITE_BUFFER_COUNT,
              .m_UniformBufferCount = 1,
              .m_ThreadCountX = k == 1 ? PARTICLE_THREADS_PER_GROUP : 1u,
              .m_ThreadCountY = 1,
              .m_ThreadCountZ = 1 }
        );
        if (core::IsInvalidHandle(system.m_Kernels[k]))
        {
            DestroyParticles(system);
            return false;
        }
    }
    system.m_VertexShader = LoadShader(device, shaderDirectory, "VSParticle", ShaderStage::VERTEX, 2, 1);
    system.m_FragmentShader = LoadShader(device, shaderDirectory, "PSParticle", ShaderStage::FRAGMENT, 0, 0);
    GraphicsPipelineDesc pipeline;
    pipeline.m_DebugName = "particles";
    pipeline.m_VertexShader = system.m_VertexShader;
    pipeline.m_FragmentShader = system.m_FragmentShader;
    pipeline.m_IsBackFaceCullingEnabled = false;
    system.m_Pipeline = CreateGraphicsPipeline(device, pipeline);
    const u32 capacity = std::max(desc.m_Capacity, 1u);
    const u32 bothUsages = BUFFER_USAGE_COMPUTE_WRITE | BUFFER_USAGE_STORAGE_READ;
    system.m_Particles = CreateBuffer
    (
        device,
        { .m_DebugName = "Particles", .m_Size = capacity * PARTICLE_BYTES, .m_Usage = bothUsages }
    );
    system.m_LiveIndices =
        CreateBuffer(device, { .m_DebugName = "ParticlesAlive", .m_Size = capacity * 4, .m_Usage = bothUsages });
    system.m_Counter = CreateBuffer
    (
        device,
        { .m_DebugName = "ParticlesCounter", .m_Size = 256, .m_Usage = BUFFER_USAGE_COMPUTE_WRITE }
    );
    system.m_DrawArguments = CreateBuffer
    (
        device,
        { .m_DebugName = "ParticlesArgs", .m_Size = 256, .m_Usage = BUFFER_USAGE_COMPUTE_WRITE | BUFFER_USAGE_INDIRECT }
    );
    system.m_QuadIndices =
        CreateBuffer(device, { .m_DebugName = "ParticlesQuad", .m_Size = 6 * 4, .m_Usage = BUFFER_USAGE_INDEX });
    const bool ok = !core::IsInvalidHandle(system.m_VertexShader) && !core::IsInvalidHandle(system.m_FragmentShader) &&
                    !core::IsInvalidHandle(system.m_Pipeline) && !core::IsInvalidHandle(system.m_Particles) &&
                    !core::IsInvalidHandle(system.m_LiveIndices) && !core::IsInvalidHandle(system.m_Counter) &&
                    !core::IsInvalidHandle(system.m_DrawArguments) && !core::IsInvalidHandle(system.m_QuadIndices);
    if (!ok)
    {
        DestroyParticles(system);
    }
    return ok;
}

void DestroyParticles(ParticleSystem& system)
{
    if (system.m_Device != nullptr)
    {
        Device& device = *system.m_Device;
        for (ComputePipelineHandle& kernel : system.m_Kernels)
        {
            DestroyComputePipeline(device, kernel);
        }
        DestroyGraphicsPipeline(device, system.m_Pipeline);
        DestroyShader(device, system.m_VertexShader);
        DestroyShader(device, system.m_FragmentShader);
        DestroyBuffer(device, system.m_Particles);
        DestroyBuffer(device, system.m_LiveIndices);
        DestroyBuffer(device, system.m_Counter);
        DestroyBuffer(device, system.m_DrawArguments);
        DestroyBuffer(device, system.m_QuadIndices);
    }
    system = ParticleSystem{};
}

bool RecordParticles(ParticleSystem& system, f32 seconds, bool readbackCount)
{
    PROFILE_ZONE("render::RecordParticles");
    Device& device = *system.m_Device;
    if (!system.m_IsInitialized)
    {
        const u32 quad[6] = { 0, 1, 2, 2, 1, 3 };
        UploadToBuffer(device, system.m_QuadIndices, 0, quad, sizeof quad);
        system.m_IsInitialized = true;
    }
    FlushUploads(device);
    const ParticleDesc& desc = system.m_Desc;
    SimulationParameters params = {};
    params.m_Emitter[0] = desc.m_EmitterPosition.m_X;
    params.m_Emitter[1] = desc.m_EmitterPosition.m_Y;
    params.m_Emitter[2] = desc.m_EmitterPosition.m_Z;
    params.m_Emitter[3] = desc.m_SpawnRadius;
    params.m_GravityDelta[0] = desc.m_Gravity.m_X;
    params.m_GravityDelta[1] = desc.m_Gravity.m_Y;
    params.m_GravityDelta[2] = desc.m_Gravity.m_Z;
    params.m_GravityDelta[3] = seconds;
    params.m_Spawn[0] = desc.m_Lifetime;
    params.m_Spawn[1] = desc.m_Speed;
    params.m_Spawn[2] = desc.m_RespawnProbability;
    params.m_Spawn[3] = desc.m_FloorHeight;
    params.m_ParticleCount = std::max(desc.m_Capacity, 1u);
    params.m_Tick = system.m_Tick++;
    SDL_GPUStorageBufferReadWriteBinding readWrite[READ_WRITE_BUFFER_COUNT] = {};
    readWrite[0].buffer = GetNative(device, system.m_Particles);
    readWrite[1].buffer = GetNative(device, system.m_LiveIndices);
    readWrite[2].buffer = GetNative(device, system.m_Counter);
    readWrite[3].buffer = GetNative(device, system.m_DrawArguments);
    const u32 groups[PARTICLE_KERNEL_COUNT] = { 1,
                                                (params.m_ParticleCount + PARTICLE_THREADS_PER_GROUP - 1) /
                                                    PARTICLE_THREADS_PER_GROUP,
                                                1 };
    for (u32 k = 0; k < PARTICLE_KERNEL_COUNT; ++k)
    {
        SDL_GPUComputePass* pass =
            SDL_BeginGPUComputePass(device.m_CommandBuffer, nullptr, 0, readWrite, READ_WRITE_BUFFER_COUNT);
        if (pass == nullptr)
        {
            CORE_LOG_ERROR("render: particle compute pass failed: %s", SDL_GetError());
            return false;
        }
        SDL_BindGPUComputePipeline(pass, GetNative(device, system.m_Kernels[k]));
        SDL_PushGPUComputeUniformData(device.m_CommandBuffer, 0, &params, sizeof params);
        SDL_DispatchGPUCompute(pass, groups[k], 1, 1);
        SDL_EndGPUComputePass(pass);
    }
    if (readbackCount)
    {
        QueueBufferReadback(device, system.m_Counter, 4, &system.m_CounterReadback);
    }
    return true;
}

void DrawParticles(
    ParticleSystem& system,
    SDL_GPURenderPass* pass,
    const core::Mat4& viewProjection,
    core::Vec3 right,
    core::Vec3 up
)
{
    PROFILE_ZONE("render::DrawParticles");
    Device& device = *system.m_Device;
    DrawConstants constants = {};
    constants.m_ViewProjection = viewProjection;
    constants.m_CameraRight[0] = right.m_X;
    constants.m_CameraRight[1] = right.m_Y;
    constants.m_CameraRight[2] = right.m_Z;
    constants.m_CameraRight[3] = system.m_Desc.m_HalfSize;
    constants.m_CameraUp[0] = up.m_X;
    constants.m_CameraUp[1] = up.m_Y;
    constants.m_CameraUp[2] = up.m_Z;
    SDL_BindGPUGraphicsPipeline(pass, GetNative(device, system.m_Pipeline));
    SDL_PushGPUVertexUniformData(device.m_CommandBuffer, 0, &constants, sizeof constants);
    SDL_GPUBuffer* storage[2] = { GetNative(device, system.m_Particles), GetNative(device, system.m_LiveIndices) };
    SDL_BindGPUVertexStorageBuffers(pass, 0, storage, 2);
    const SDL_GPUBufferBinding indexBinding = { .buffer = GetNative(device, system.m_QuadIndices), .offset = 0 };
    SDL_BindGPUIndexBuffer(pass, &indexBinding, SDL_GPU_INDEXELEMENTSIZE_32BIT);
    SDL_DrawGPUIndexedPrimitivesIndirect(pass, GetNative(device, system.m_DrawArguments), 0, 1);
}

u32 ParticleLiveCount(const ParticleSystem& system)
{
    u32 count = 0;
    if (system.m_CounterReadback.size() >= 4)
    {
        std::memcpy(&count, system.m_CounterReadback.data(), 4);
    }
    return count;
}

void ComputeCameraAxes(core::Vec3 position, core::Vec3 target, core::Vec3& right, core::Vec3& up)
{
    const core::Vec3 forward = Normalize(target - position);
    right = Normalize(Cross(forward, { 0.0f, 1.0f, 0.0f }));
    up = Cross(right, forward);
}
}  // namespace render
