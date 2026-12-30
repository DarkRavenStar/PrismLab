// Source/Render/ParticleSystem.cpp
// GPU particles on SDL GPU compute and one indirect indexed draw; see ParticleSystem.h.

#include "ParticleSystem.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "SDL3/SDL.h"

#include "ShaderBlobs.h"

#include "Core/Log.h"
#include "Profile/Profile.h"

namespace
{

	constexpr u32 READ_WRITE_BUFFER_COUNT = 4; // particles, alive list, counter, draw arguments
	const char* const KERNEL_NAMES[render::PARTICLE_KERNEL_COUNT] =
	{
		"CSReset",
		"CSSimulate",
		"CSDrawArguments",
	};
	// the simulate kernel's place in KERNEL_NAMES: the one that runs a thread per particle
	constexpr u32 SIMULATE_KERNEL = 1;
	// Loaded in that place instead when the device has the wave-ops tier: the same step, one atomic add per wave.
	const char* const WAVE_SIMULATE_KERNEL_NAME = "CSSimulateWave";
	// The groups one dispatch may have along one axis on every device (Vulkan's guaranteed maxComputeWorkGroupCount,
	// D3D12's limit): the simulation is one dispatch over every particle.
	constexpr u32 MAX_DISPATCH_GROUPS = 65535;
	constexpr u32 MAX_PARTICLES = MAX_DISPATCH_GROUPS * render::PARTICLE_THREADS_PER_GROUP;
	// ParticleDesc::m_Capacity's reflected `max` (ParticleDesc.h, a literal: the reflection tags take no constants)
	static_assert(MAX_PARTICLES == 4194240, "ParticleDesc.h m_Capacity max is MAX_PARTICLES");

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
} // namespace

namespace render
{
	// One compute pipeline per kernel; false when a shader blob is missing or a pipeline does not build.
	static bool CreateParticleKernels(ParticleSystem& system, render::Device& device, const char* shaderDirectory)
	{
		const bool usesWaveOps = HasTier(device.m_Capabilities, DEVICE_TIER_WAVE_OPS);

		for (u32 k = 0; k < render::PARTICLE_KERNEL_COUNT; ++k)
		{
			const char* const entry = k == SIMULATE_KERNEL && usesWaveOps ? WAVE_SIMULATE_KERNEL_NAME : KERNEL_NAMES[k];
			std::vector<u8> spirv;
			std::vector<u8> dxil;

			if (!render::ReadShaderBlobForBackend(shaderDirectory, "Particles", entry, UsesSPIRVShaders(device), spirv, dxil))
			{
				return false;
			}

			system.m_Kernels[k] = CreateComputePipeline
			(
				device,
				{
					.m_DebugName = entry,
					.m_EntryPoint = entry,
					.m_Spirv = spirv.data(),
					.m_SpirvSize = static_cast<u32>(spirv.size()),
					.m_Dxil = dxil.data(),
					.m_DxilSize = static_cast<u32>(dxil.size()),
					.m_ReadOnlyStorageBufferCount = 0,
					.m_ReadWriteStorageBufferCount = READ_WRITE_BUFFER_COUNT,
					.m_UniformBufferCount = 1,
					.m_ThreadCountX = k == SIMULATE_KERNEL ? render::PARTICLE_THREADS_PER_GROUP : 1u,
					.m_ThreadCountY = 1,
					.m_ThreadCountZ = 1,
				}
			);

			if (core::IsNullHandle(system.m_Kernels[k]))
			{
				return false;
			}
		}

		return true;
	}

	// The particle, alive-list, counter, draw-argument and quad-index buffers; a failed one stays null.
	static void CreateParticleBuffers(ParticleSystem& system, render::Device& device, u32 requestedCapacity)
	{
		const u32 capacity = std::max(requestedCapacity, 1u);
		const u32 bothUsages = BUFFER_USAGE_COMPUTE_WRITE | BUFFER_USAGE_STORAGE_READ;
		system.m_Particles = CreateBuffer
		(
			device,
			{
				.m_DebugName = "Particles",
				.m_Size = capacity * PARTICLE_BYTES,
				.m_Usage = bothUsages,
			}
		);

		system.m_LiveIndices = CreateBuffer
		(
			device,
			{
				.m_DebugName = "ParticlesAlive",
				.m_Size = capacity * 4,
				.m_Usage = bothUsages,
			}
		);

		system.m_Counter = CreateBuffer
		(
			device,
			{
				.m_DebugName = "ParticlesCounter",
				.m_Size = 256,
				.m_Usage = BUFFER_USAGE_COMPUTE_WRITE,
			}
		);

		system.m_DrawArguments = CreateBuffer
		(
			device,
			{
				.m_DebugName = "ParticlesArgs",
				.m_Size = 256,
				.m_Usage = BUFFER_USAGE_COMPUTE_WRITE | BUFFER_USAGE_INDIRECT,
			}
		);

		system.m_QuadIndices = CreateBuffer
		(
			device,
			{
				.m_DebugName = "ParticlesQuad",
				.m_Size = 6 * static_cast<u32>(sizeof(u16)),
				.m_Usage = BUFFER_USAGE_INDEX,
			}
		);
	}

	bool CreateParticles
	(
		ParticleSystem& system,
		render::Device& device,
		const ParticleDesc& desc,
		const char* shaderDirectory,
		u32 sampleCount
	)
	{
		system = ParticleSystem{};
		system.m_Device = &device;
		system.m_Desc = desc;
		system.m_SampleCount = sampleCount;

		// Before the buffer sizes below: capacity * PARTICLE_BYTES wraps in u32 for a large capacity, and the kernels
		// would then write past a small buffer.
		if (desc.m_Capacity > MAX_PARTICLES)
		{
			CORE_LOG_ERROR("render: %u particles asked for, at most %u are possible", desc.m_Capacity, MAX_PARTICLES);

			DestroyParticles(system);

			return false;
		}

		if (!CreateParticleKernels(system, device, shaderDirectory))
		{
			DestroyParticles(system);

			return false;
		}

		system.m_VertexShader = render::CreateShaderFromBlobs
		(
			device,
			core::HeapAllocator(),
			shaderDirectory,
			"Particles",
			"VSParticle",
			{
				.m_Stage = render::ShaderStage::VERTEX,
				.m_StorageBufferCount = 2,
				.m_UniformBufferCount = 1,
			}
		);

		system.m_FragmentShader = render::CreateShaderFromBlobs
		(
			device,
			core::HeapAllocator(),
			shaderDirectory,
			"Particles",
			"PSParticle",
			{ .m_Stage = render::ShaderStage::FRAGMENT }
		);

		GraphicsPipelineDesc pipeline;
		pipeline.m_DebugName = "particles";
		pipeline.m_DepthFormat = ChooseSceneDepthFormat(device.m_Capabilities);
		pipeline.m_VertexShader = system.m_VertexShader;
		pipeline.m_FragmentShader = system.m_FragmentShader;
		pipeline.m_IsBackFaceCullingEnabled = false;
		pipeline.m_SampleCount = sampleCount;
		system.m_Pipeline = CreateGraphicsPipeline(device, pipeline);
		CreateParticleBuffers(system, device, desc.m_Capacity);

		const bool hasVertexShader = !core::IsNullHandle(system.m_VertexShader);
		const bool hasFragmentShader = !core::IsNullHandle(system.m_FragmentShader);
		const bool hasPipeline = !core::IsNullHandle(system.m_Pipeline);
		const bool hasParticles = !core::IsNullHandle(system.m_Particles);
		const bool hasLiveIndices = !core::IsNullHandle(system.m_LiveIndices);
		const bool hasCounter = !core::IsNullHandle(system.m_Counter);
		const bool hasDrawArguments = !core::IsNullHandle(system.m_DrawArguments);
		const bool hasQuadIndices = !core::IsNullHandle(system.m_QuadIndices);
		const bool ok = hasVertexShader &&
			hasFragmentShader &&
			hasPipeline &&
			hasParticles &&
			hasLiveIndices &&
			hasCounter &&
			hasDrawArguments &&
			hasQuadIndices;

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
			render::Device& device = *system.m_Device;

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

		if (system.m_Device == nullptr)
		{
			return false;
		}

		render::Device& device = *system.m_Device;
		bool areQuadIndicesQueued = true;

		if (!system.m_IsInitialized)
		{
			const u16 quad[6] = { 0, 1, 2, 2, 1, 3 };
			areQuadIndicesQueued = UploadToBuffer(device, system.m_QuadIndices, 0, quad, sizeof quad);
		}

		// Without a command buffer (native Vulkan outside a frame) the copy stays pending and the step fails below. That
		// is safe: nothing records the copy before the next BeginFrame, which drops it and rewinds the ring, and the
		// system stays uninitialized, so the next step uploads the indices again.
		FlushUploads(device);
		const ParticleDesc& desc = system.m_Desc;
		SimulationParameters params = {};
		params.m_Emitter[0] = desc.m_EmitterPosition[0];
		params.m_Emitter[1] = desc.m_EmitterPosition[1];
		params.m_Emitter[2] = desc.m_EmitterPosition[2];
		params.m_Emitter[3] = desc.m_SpawnRadius;
		params.m_GravityDelta[0] = desc.m_Gravity[0];
		params.m_GravityDelta[1] = desc.m_Gravity[1];
		params.m_GravityDelta[2] = desc.m_Gravity[2];
		params.m_GravityDelta[3] = seconds;
		params.m_Spawn[0] = desc.m_Lifetime;
		params.m_Spawn[1] = desc.m_Speed;
		params.m_Spawn[2] = desc.m_RespawnProbability;
		params.m_Spawn[3] = desc.m_FloorHeight;
		params.m_ParticleCount = std::max(desc.m_Capacity, 1u);
		params.m_Tick = system.m_Tick;
		const BufferHandle readWrite[READ_WRITE_BUFFER_COUNT] =
		{
			system.m_Particles,
			system.m_LiveIndices,
			system.m_Counter,
			system.m_DrawArguments,
		};

		const u32 groups[render::PARTICLE_KERNEL_COUNT] =
		{
			1,
			(params.m_ParticleCount + render::PARTICLE_THREADS_PER_GROUP - 1) / render::PARTICLE_THREADS_PER_GROUP,
			1,
		};

		for (u32 k = 0; k < render::PARTICLE_KERNEL_COUNT; ++k)
		{
			if (!BeginComputePass(device, readWrite, READ_WRITE_BUFFER_COUNT))
			{
				return false;
			}

			BindComputePipeline(device, system.m_Kernels[k]);
			PushComputeUniforms(device, 0, &params, sizeof params);
			Dispatch(device, groups[k], 1, 1);
			EndComputePass(device);
		}

		// Only after every kernel was recorded: the draw reads arguments the last one writes, and the simulation clears
		// the particles at tick 0. A step that failed, or whose quad upload failed, is made up by the next one.
		++system.m_Tick;
		system.m_IsInitialized = system.m_IsInitialized || areQuadIndicesQueued;

		if (readbackCount)
		{
			QueueBufferReadback(device, system.m_Counter, 4, &system.m_CounterReadback);
		}

		return true;
	}

	void NoteParticleFrameEnd(ParticleSystem& system, bool isSubmitted)
	{
		if (system.m_IsFirstStepSubmitted || system.m_Tick == 0)
		{
			return;
		}

		if (isSubmitted)
		{
			system.m_IsFirstStepSubmitted = true;

			return;
		}

		system.m_Tick = 0;
		system.m_IsInitialized = false;
	}

	void DrawParticles
	(
		ParticleSystem& system,
		render::Device& device,
		const core::Mat4& viewProjection,
		core::Vec3 right,
		core::Vec3 up
	)
	{
		PROFILE_ZONE("render::DrawParticles");

		if (!system.m_IsInitialized)
		{
			// no step was recorded in full yet (quad indices, particles, draw arguments); recording tries again
			return;
		}

		DrawConstants constants = {};
		constants.m_ViewProjection = viewProjection;
		constants.m_CameraRight[0] = right.x;
		constants.m_CameraRight[1] = right.y;
		constants.m_CameraRight[2] = right.z;
		constants.m_CameraRight[3] = system.m_Desc.m_HalfSize;
		constants.m_CameraUp[0] = up.x;
		constants.m_CameraUp[1] = up.y;
		constants.m_CameraUp[2] = up.z;
		BindGraphicsPipeline(device, system.m_Pipeline);
		PushVertexUniforms(device, 0, &constants, sizeof constants);
		const BufferHandle storage[2] = { system.m_Particles, system.m_LiveIndices };
		BindVertexStorageBuffers(device, 0, storage, 2);
		BindIndexBuffer(device, system.m_QuadIndices, IndexType::UINT16);
		DrawIndexedIndirect(device, system.m_DrawArguments, 0, 1);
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

	ParticleDesc MakeStressParticleDesc(u32 instanceCount, f32 spacing, u32 capacity)
	{
		const f32 extent = std::ceil(std::cbrt(static_cast<f32>(std::max(instanceCount, 1u)))) * spacing;

		return
		{
			.m_Capacity = capacity,
			.m_EmitterPosition = { 0.0f, -extent * 0.15f, 0.0f },
			.m_SpawnRadius = extent * 0.06f,
			.m_Gravity = { 0.0f, -extent * 0.06f, 0.0f },
			.m_Lifetime = 4.0f,
			.m_Speed = extent * 0.11f,
			.m_RespawnProbability = 0.05f,
			.m_HalfSize = extent * 0.0025f,
		};
	}

	void ComputeCameraAxes(core::Vec3 position, core::Vec3 target, core::Vec3& right, core::Vec3& up)
	{
		const core::Vec3 forward = Normalize(target - position);
		// A world-up cross product near the poles is too small to give a stable billboard basis.
		constexpr f32 MINIMUM_AXIS_LENGTH = 0.0001f;
		core::Vec3 side = Cross
		(
			forward,
			{
				.x = 0.0f,
				.y = 1.0f,
				.z = 0.0f,
			}
		);

		if (Length(side) < MINIMUM_AXIS_LENGTH)
		{
			side = Cross
			(
				forward,
				{
					.x = 0.0f,
					.y = 0.0f,
					.z = 1.0f,
				}
			);
		}

		right = Normalize(side);
		up = Cross(right, forward);
	}
} // namespace render
