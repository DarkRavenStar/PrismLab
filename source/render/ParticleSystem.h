// source/render/ParticleSystem.h
// GPU particles: a fixed pool of particles simulated by compute kernels (shaders/Particles.hlsl); the same kernels
// compact the live ones into a list and write the arguments of one indexed indirect draw, so the CPU never learns how many
// particles are alive (only the statistics read the counter back). Used by the showcase: many models plus particles.
//
//   ParticleSystem particles;  CreateParticles(particles, device, { .m_Capacity = 1000000 }, shaderDirectory);
//   renderer.m_Particles = &particles;           // RenderScene then simulates before and draws inside the forward pass
//   ...  DestroyParticles(particles);
// Or by hand: RecordParticles(system, dt) between BeginFrame and the render pass, DrawParticles inside the pass.
// What SDL GPU cannot do here (BENCHMARKS.md): the draw count comes from a CPU-side constant (one command), there is no
// DrawIndirectCount, so the live count is only the instance count of that one command; blending is not available in the device
// wrapper, so particles are opaque discs.
#pragma once

#include <core/BasicTypes.h>
#include <core/Math.h>

#include "Device.h"

struct SDL_GPURenderPass;

namespace render
{
constexpr u32 PARTICLE_BYTES = 32;  // float3 position, age, float3 velocity, life
constexpr u32 PARTICLE_KERNEL_COUNT = 3;  // reset, simulate, args
constexpr u32 PARTICLE_THREADS_PER_GROUP = 64;

struct ParticleDesc
{
    u32 m_Capacity = 65536;
    core::Vec3 m_EmitterPosition = { 0.0f, 0.0f, 0.0f };
    f32 m_SpawnRadius = 2.0f;
    core::Vec3 m_Gravity = { 0.0f, -4.0f, 0.0f };
    f32 m_Lifetime = 3.0f;  // mean seconds
    f32 m_Speed = 6.0f;  // mean launch speed
    f32 m_RespawnProbability = 0.15f;  // per step, for a dead particle: sets the steady-state share of live ones
    f32 m_FloorHeight = -1e9f;  // particles that fall below die
    f32 m_HalfSize = 0.05f;  // half edge of a quad, world units
};

struct ParticleSystem
{
    Device* m_Device = nullptr;
    ParticleDesc m_Desc;
    ComputePipelineHandle m_Kernels[PARTICLE_KERNEL_COUNT];
    ShaderHandle m_VertexShader;
    ShaderHandle m_FragmentShader;
    GraphicsPipelineHandle m_Pipeline;
    BufferHandle m_Particles;
    BufferHandle m_LiveIndices;
    BufferHandle m_Counter;
    BufferHandle m_DrawArguments;
    BufferHandle m_QuadIndices;
    bool m_IsInitialized = false;  // the buffers were cleared by the first RecordParticles
    u32 m_Tick = 0;
    std::vector<u8> m_CounterReadback;  // the live count of the last submitted frame (4 bytes) once EndFrame has run
};

// Loads particles.{CSReset,CSSimulate,CSDrawArguments,VSParticle,PSParticle}.{spv,dxil} from `shaderDirectory`; false when missing.
bool CreateParticles(ParticleSystem& system, Device& device, const ParticleDesc& desc, const char* shaderDirectory);
void DestroyParticles(ParticleSystem& system);

// Records the three compute passes for a step of `seconds`; needs BeginFrame and must run outside a render pass. Also uploads
// the clear state and the quad index buffer the first time. `readbackCount` queues the live-count readback.
bool RecordParticles(ParticleSystem& system, f32 timeStep, bool readsBackLiveCount);

// Draws the live particles inside a render pass of the forward target (indirect, one command). `right` and `up` are the
// camera's axes in world space.
void DrawParticles
(
    ParticleSystem& system,
    SDL_GPURenderPass* pass,
    const core::Mat4& viewProjection,
    core::Vec3 right,
    core::Vec3 up
);

// The live count read back by the last frame that asked (0 before any).
u32 ParticleLiveCount(const ParticleSystem& system);

// Camera axes for a camera at `position` looking at `target` with +Y up: for the billboards.
void ComputeCameraAxes(core::Vec3 position, core::Vec3 target, core::Vec3& right, core::Vec3& up);
}  // namespace render
