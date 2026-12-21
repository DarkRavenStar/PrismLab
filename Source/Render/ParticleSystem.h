// Source/Render/ParticleSystem.h
// GPU particles: a fixed pool of particles simulated by compute kernels (Shaders/Particles.hlsl); the same kernels
// compact the live ones into a list and write the arguments of one indexed indirect draw, so the CPU never learns how many
// particles are alive (only the statistics read the counter back). Used by the showcase: many models plus particles.
//
//   ParticleSystem particles;  CreateParticles(particles, device, { .m_Capacity = 1000000 }, shaderDirectory);
//   renderer.m_Particles = &particles;           // RenderScene then simulates before and draws inside the forward pass
//   ...  DestroyParticles(particles);
// Or by hand: RecordParticles(system, dt) between BeginFrame and the render pass, DrawParticles inside the pass.
// What SDL GPU cannot do here (Docs/Benchmarks/Render.md): the draw count comes from a CPU-side constant (one command), there is no
// DrawIndirectCount, so the live count is only the instance count of that one command; the particle pipeline does not enable
// blending, so particles are opaque discs.

#pragma once

#include <vector>

#include "Device.h"
#include "ParticleDesc.h"

#include "Core/BasicTypes.h"
#include "Core/Math.h"

namespace render
{
	inline constexpr u32 PARTICLE_BYTES = 32; // float3 position, age, float3 velocity, life
	inline constexpr u32 PARTICLE_KERNEL_COUNT = 3; // reset, simulate, args
	inline constexpr u32 PARTICLE_THREADS_PER_GROUP = 64;

	struct ParticleSystem
	{
		Device* m_Device = nullptr;
		ParticleDesc m_Desc;
		ComputePipelineHandle m_Kernels[PARTICLE_KERNEL_COUNT];
		ShaderHandle m_VertexShader;
		ShaderHandle m_FragmentShader;
		GraphicsPipelineHandle m_Pipeline;
		// samples per pixel m_Pipeline was made for: the forward pass that draws the particles must have as many
		u32 m_SampleCount = SINGLE_SAMPLE;
		BufferHandle m_Particles;
		BufferHandle m_LiveIndices;
		BufferHandle m_Counter;
		BufferHandle m_DrawArguments;
		BufferHandle m_QuadIndices;
		// a RecordParticles recorded the quad upload and every kernel: the draw may run
		bool m_IsInitialized = false;
		// the frame that recorded the tick 0 clear reached the GPU
		bool m_IsFirstStepSubmitted = false;
		// steps recorded in full: the simulation clears at tick 0, including after u32 wraparound
		// (2^32 steps: about 50 days at 1000 steps per second, 2.2 years at 60)
		u32 m_Tick = 0;
		// the live count of the last submitted frame (4 bytes) once EndFrame has run
		std::vector<u8> m_CounterReadback;
	};

	// Loads Particles.{CSReset,CSSimulate,CSDrawArguments,VSParticle,PSParticle}.{spv,dxil} from `shaderDirectory`; false when missing.
	// With the wave-ops tier (native Vulkan) CSSimulateWave.spv takes CSSimulate's place.
	// `sampleCount`: the samples per pixel of the renderer that draws them (Renderer::m_SampleCount).
	bool CreateParticles
	(
		ParticleSystem& system,
		Device& device,
		const ParticleDesc& desc,
		const char* shaderDirectory,
		u32 sampleCount = SINGLE_SAMPLE
	);

	void DestroyParticles(ParticleSystem& system);

	// Records the three compute passes for a step of `seconds`; needs BeginFrame and must run outside a render pass. Also uploads
	// the clear state and the quad index buffer the first time. `readbackCount` queues the live-count readback.
	bool RecordParticles(ParticleSystem& system, f32 seconds, bool readbackCount);

	// Tells the system what EndFrame returned for a frame that may have recorded a step (RenderScene does it; a caller of
	// RecordParticles calls it after its own EndFrame). Until one such frame was submitted, a failed one makes the next
	// step the first again: the clear and the quad upload recorded in it never ran.
	void NoteParticleFrameEnd(ParticleSystem& system, bool isSubmitted);

	// Draws the live particles inside a render pass of the forward target (indirect, one command). `right` and `up` are the
	// camera's axes in world space.
	void DrawParticles
	(
		ParticleSystem& system,
		Device& device,
		const core::Mat4& viewProjection,
		core::Vec3 right,
		core::Vec3 up
	);

	// The live count read back by the last frame that asked (0 before any).
	u32 ParticleLiveCount(const ParticleSystem& system);

	// The fountain of the stress scene: in the middle of its lattice of `instanceCount` instances `spacing` apart and scaled to
	// its size (the command line's --particles and the editor's Renderer Stress panel).
	ParticleDesc MakeStressParticleDesc(u32 instanceCount, f32 spacing, u32 capacity);

	// Camera axes for a camera at `position` looking at `target` with +Y up: for the billboards.
	void ComputeCameraAxes(core::Vec3 position, core::Vec3 target, core::Vec3& right, core::Vec3& up);
} // namespace render
