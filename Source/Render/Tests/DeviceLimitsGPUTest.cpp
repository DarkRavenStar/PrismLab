// Source/Render/Tests/DeviceLimitsGPUTest.cpp
// Resource caps and lifetimes on a real device, per backend:
//
// Caps:
//   - 200 sampled textures and 200 storage buffers live at once.
//
// Bindless slots:
//   - Textures destroyed inside a frame give their heap slots back only after the frame's wait.
//   - So the textures created right after them in the same frame get other slots.
//   - Native Vulkan. The validation layer, when installed, checks the descriptors.
//
// Unchanged binds (native Vulkan, no draw or dispatch):
//   - Binding the texture and storage buffer already bound leaves the stage's descriptor sets clean.
//   - Binding another resource or destroying a bound one marks them dirty.
//   - That includes the read-write resources of a compute pass.
//
// Bound pipelines (native Vulkan, no draw or dispatch):
//   - Binding the graphics or compute pipeline already bound leaves the sets clean.
//   - A pipeline created in a destroyed one's slot and the first bind of a new pass are recorded.
//   - Skipped when the shader blobs are not built.
//
// Descriptor-set cache (native Vulkan, dispatches without work groups):
//   - Two frames that each bind more distinct resource sets than the cache holds record every dispatch.
//   - The cache stays at its capacity.
//   - The repeated frame hits the cached sets and creates no pool.
//   - The next frame's sweep drops the sets of the destroyed buffers.
//   - Skipped when the shader blobs are not built.
//
// Frame-data ring (native Vulkan, skipped without shaders):
//   - Growth keeps earlier slot data.
//   - Same-size rollover packs all stages and preserves a pending dispatch.
//   - A push that still cannot fit is marked lost and makes EndFrame return false.
//   - A frame with one rollover in each of more passes than the rollover limit loses nothing.
//     That is because a pass after a rollover submits and frees the replaced rings.
//   - Each frame slot has a ring: a frame in every slot grows its own and leaves the others.
//
// Frame slot data (native Vulkan, on a device of its own with two slots):
//   - A frame submitted only after the next frame was recorded still reads its own pushed constants and uploaded bytes.
//   - Skipped without shaders.
//   - Not run when PRISMLAB_FRAME_SLOTS holds the device at one slot.
//
// Broken binds (native Vulkan, skipped when the shader blobs are not built):
//   - After a bind of a dead vertex or index buffer, the draws that would read the buffer bound before it are not recorded.
//   - That holds in the next pass of the frame too.
//
// Failed particle step (native Vulkan, skipped when the shader blobs are not built):
//   - A step recorded outside a frame leaves the system not drawable and at tick 0.
//   - The next frame drops the upload it left pending.
//
// Particle capacity:
//   - More particles than one dispatch can simulate are refused.
//   - Skipped when the shader blobs are not built: without them every creation fails.
//
// Refused work:
//   - A pipeline with a destroyed fragment shader.
//   - A pass with too many colour attachments.
//   - Native Vulkan: a render pass with a destroyed attachment, which moves no image.
//   - Native Vulkan: a compute pass with a destroyed read-write texture, which moves no image.
//
// Ordered failures (native Vulkan, VulkanDevice::m_Faults):
//   - A readback allocation, a graphics submit and an async-compute submit that fail make EndFrame return false.
//     The next frame works.
//   - A failed set layout is not cached.
//   - The async compute queue binds compute-writable textures only.
//   - A material program whose white texture was not filled drops it and makes it again, at the next submit or poll.
//
// Barrier count and validation:
//   - A frame with a readback counts the barriers it recorded in Device::m_BarriersThisFrame.
//   - The next frame starts the count over (native Vulkan).
//   - The validation layer reported nothing (GetValidationMessageCount).
//   - The layer loads with PRISMLAB_VULKAN_VALIDATION=1.
//
//   PrismLabRenderDeviceLimitsGPUTests [--backend direct3d12|sdlgpu-vulkan|vulkan] [--frame-slots 1|2]
//   exit 0 = pass, 1 = fail, 77 = skipped

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "GPUTestSupport.h"

#include "Material/ShaderService.h"
#include "Render/Device.h"
#include "Render/MaterialProgram.h"
#include "Render/ParticleSystem.h"
#include "Render/Renderer.h" // DefaultShaderDirectory
#include "Render/ShaderBlobs.h"
#include "Render/Vulkan/VulkanDevice.h"
#include "Render/Vulkan/VulkanMemory.h"
#include "Render/Vulkan/VulkanPresentation.h"

// 1 where the build has to make the shader blobs (Tests/CMakeLists.txt).
#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	constexpr bool ARE_SHADER_BLOBS_REQUIRED = PRISMLAB_HAS_SHADER_BLOBS != 0;
	// CTest SKIP_RETURN_CODE (GPUTestSupport.h)
	constexpr int EXIT_SKIPPED = render::gputest::EXIT_SKIPPED;
	constexpr u32 RESOURCE_COUNT = 200; // above 64, well below the limit
	constexpr u32 TEXTURE_SIZE = 4;
	constexpr u32 BUFFER_BYTES = 256;
	constexpr u32 REUSE_COUNT = 8; // textures destroyed and created again inside one frame
	// characters of the compiled shaders' folder path
	constexpr u32 SHADER_DIRECTORY_CAPACITY = 512;
	// Resource counts of the Particles.hlsl entry points the pipeline checks build from.
	// CSReset's set: particles, live list, counter, draw arguments
	constexpr u32 PARTICLE_READ_WRITE_BUFFER_COUNT = 4;
	constexpr u32 PARTICLE_VERTEX_BUFFER_COUNT = 2; // VSParticle: particles, live list
	// resource sets of one frame, above the descriptor-set cache's capacity
	constexpr u32 DISTINCT_SET_COUNT = 10000;
	// pairs of them make DISTINCT_SET_COUNT different sets
	constexpr u32 DISTINCT_BUFFER_COUNT = 101;
	// Full-section uniform pushes of one frame: a few more than the frame-data ring holds at creation.
	constexpr u32 RING_OVERFLOW_PUSH_COUNT = render::vulkan::FRAME_DATA_RING_BYTES / render::vulkan::UNIFORM_SECTION_BYTES + 8;
	constexpr u32 KEPT_UNIFORM_VALUE = 0x5eed5eedu; // pushed before the ring grows, read back after
	constexpr u8 FILLING_UNIFORM_BYTE = 0xa5u;
	// Full barriers a frame with a buffer readback records: before the readback copies, and at the end of the frame.
	constexpr u32 READBACK_FRAME_FULL_BARRIERS = 2;
	// A frame that starts while an earlier one is still in flight records one full barrier to order the objects they share.
	constexpr u32 MAX_FRAME_START_BARRIERS = 1;
	// along one axis, guaranteed by Vulkan and Direct3D 12
	constexpr u32 MAX_DISPATCH_GROUPS = 65535;
	// Times PARTICLE_BYTES this is 2^32 + 32768: a small buffer in 32 bits.
	constexpr u32 WRAPPING_PARTICLE_CAPACITY = 134217728u + 1024u;
	constexpr u32 UNIFORM_BYTES = 96; // the draw constants of Particles.hlsl
	constexpr u32 COPIED_CONSTANT_COUNT = 4; // the uint4 that DeviceLimitsTest.hlsl copies
	// First constant of the copy in the frame that grows the ring and in the one after it. They differ, so values the
	// first frame left in the buffer cannot satisfy the second.
	constexpr u32 GROWING_FRAME_CONSTANT = 0xc0de0100u;
	constexpr u32 REPEATED_FRAME_CONSTANT = 0xc0de0200u;
	// Added to a frame's constants for its dispatch after a rollover, so the two dispatches copy different values.
	constexpr u32 LATE_CONSTANT_DIFFERENCE = 0x1000u;
	// First constant of the frame that rolls the ring over in each of its passes; each pass adds its index times this step.
	constexpr u32 ACROSS_PASSES_CONSTANT = 0xc0de0300u;
	constexpr u32 ACROSS_PASSES_STEP = 0x10u;
	// Each frame slot's growing frame adds its index times this step to GROWING_FRAME_CONSTANT.
	constexpr u32 GROWING_FRAME_STEP = 0x10u;
	// Frames of the frame slot data section, each in a slot of its own.
	constexpr u32 SLOT_DATA_FRAME_COUNT = 2;
	// First constant of that section's first frame; the second frame adds the step.
	constexpr u32 SLOT_DATA_CONSTANT = 0xc0de0400u;
	constexpr u32 SLOT_DATA_STEP = 0x100u;
	u32 g_FailureCount = 0;
	bool g_HasSkippedSection = false;
	u32 g_NativeVulkanOnlySectionCount = 0; // sections this backend does not have (SkipUnlessNativeVulkan)

	void Check(bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		g_FailureCount += ok ? 0u : 1u;
	}

	// For a section that found no shader blob: a failed check where the build has to make them, else a skipped section,
	// which the exit code reports.
	void ReportMissingShaderBlobs()
	{
		if constexpr (ARE_SHADER_BLOBS_REQUIRED)
		{
			Check(false, "shader blobs of this build");
		}
		else
		{
			std::printf("  skipped: shader blobs not built here (they need DXC)\n");
			g_HasSkippedSection = true;
		}
	}

	// For a section that only native Vulkan has: on another backend it prints that and counts the section. This is not a
	// skipped section (exit code 77): the path does not exist on that backend, so a run there that passes the rest is a pass.
	bool SkipUnlessNativeVulkan(const render::Device& device)
	{
		const bool isNativeVulkan = device.m_Backend == render::DeviceBackend::VULKAN;

		if (!isNativeVulkan)
		{
			std::printf("  not on this backend: native Vulkan only\n");
			++g_NativeVulkanOnlySectionCount;
		}

		return !isNativeVulkan;
	}

	// For a section that needs a device capability tier: when the tier is absent (unsupported or disabled), print a skip
	// line with the tier name and mark the run as having a skipped section (exit code 77).
	bool SkipUnlessTier(const render::Device& device, u32 tierBit)
	{
		const bool hasTier = render::HasTier(device.m_Capabilities, tierBit);

		if (!hasTier)
		{
			const char* tierName = render::GetTierName(tierBit);
			std::printf("  skipped: device lacks %s tier\n", tierName != nullptr ? tierName : "required");
			g_HasSkippedSection = true;
		}

		return !hasTier;
	}

	render::BufferHandle CreateSmallBuffer(render::Device& device)
	{
		return render::CreateBuffer
		(
			device,
			{
				.m_DebugName = "LimitsBuffer",
				.m_Size = BUFFER_BYTES,
				.m_Usage = render::BUFFER_USAGE_STORAGE_READ,
			}
		);
	}

	render::TextureHandle CreateSmallTexture(render::Device& device)
	{
		return render::CreateTexture
		(
			device,
			{
				.m_DebugName = "LimitsTexture",
				.m_Width = TEXTURE_SIZE,
				.m_Height = TEXTURE_SIZE,
				.m_Format = render::TextureFormat::RGBA8,
			}
		);
	}

	void CheckCaps(render::Device& device)
	{
		std::printf("Caps\n");
		std::vector<render::TextureHandle> textures;
		std::vector<render::BufferHandle> buffers;
		bool areTexturesValid = true;
		bool areBuffersValid = true;

		for (u32 i = 0; i < RESOURCE_COUNT; ++i)
		{
			textures.push_back(CreateSmallTexture(device));
			areTexturesValid = areTexturesValid && !core::IsNullHandle(textures.back());
			buffers.push_back(CreateSmallBuffer(device));
			areBuffersValid = areBuffersValid && !core::IsNullHandle(buffers.back());
		}

		Check(areTexturesValid, "200 textures at once");
		Check(areBuffersValid, "200 storage buffers at once");

		for (const render::TextureHandle texture : textures)
		{
			render::DestroyTexture(device, texture);
		}

		for (const render::BufferHandle buffer : buffers)
		{
			render::DestroyBuffer(device, buffer);
		}
	}

	// Native Vulkan only: inside a frame, a destroyed texture's heap slot is not handed to a texture created later in the frame.
	void CheckBindlessSlotsWaitForTheFrame(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Bindless slots\n");
		const render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		render::TextureHandle old[REUSE_COUNT] = {};
		std::vector<u32> oldSlots;

		for (render::TextureHandle& texture : old)
		{
			texture = CreateSmallTexture(device);
			oldSlots.push_back(vk.m_Textures[texture.m_Index].m_BindlessIndex);
		}

		// Without a bindless heap (tier off or not supported) every slot is invalid and nothing below could fail.
		bool hasHeapSlots = true;

		for (const u32 oldSlot : oldSlots)
		{
			hasHeapSlots = hasHeapSlots && oldSlot != render::INVALID_BINDLESS_INDEX;
		}

		if (!hasHeapSlots)
		{
			std::printf("  skipped: this device has no bindless heap slots for textures\n");
			g_HasSkippedSection = true;

			for (const render::TextureHandle texture : old)
			{
				render::DestroyTexture(device, texture);
			}

			return;
		}

		bool isReused = false;
		render::TextureHandle fresh[REUSE_COUNT] = {};

		if (render::BeginFrame(device))
		{
			for (const render::TextureHandle texture : old)
			{
				render::DestroyTexture(device, texture);
			}

			for (render::TextureHandle& texture : fresh)
			{
				texture = CreateSmallTexture(device);
				const u32 slot = vk.m_Textures[texture.m_Index].m_BindlessIndex;

				for (const u32 oldSlot : oldSlots)
				{
					isReused = isReused || (slot != render::INVALID_BINDLESS_INDEX && slot == oldSlot);
				}
			}

			Check(render::EndFrame(device, {}, nullptr), "frame submitted");
		}
		else
		{
			Check(false, "BeginFrame");
		}

		Check(!isReused, "no heap slot is reused inside the frame that freed it");

		for (const render::TextureHandle texture : fresh)
		{
			render::DestroyTexture(device, texture);
		}
	}

	// Native Vulkan only: binding what is already bound must not mark the descriptor sets for a rebind; a change must.
	// The flag is cleared by hand where a draw would clear it.
	void CheckUnchangedBindsStayClean(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Unchanged binds\n");
		render::vulkan::StageBindings& bindings = device.m_Vulkan->m_Stages[render::vulkan::STAGE_FRAGMENT];
		const render::TextureHandle textures[2] =
		{
			CreateSmallTexture(device),
			CreateSmallTexture(device),
		};

		const render::BufferHandle buffers[2] = { CreateSmallBuffer(device), CreateSmallBuffer(device) };
		render::BindFragmentTextures(device, 0, &textures[0], 1);
		render::BindFragmentStorageBuffers(device, 0, &buffers[0], 1);
		bindings.m_AreResourcesDirty = false;
		render::BindFragmentTextures(device, 0, &textures[0], 1);
		render::BindFragmentStorageBuffers(device, 0, &buffers[0], 1);
		Check(!bindings.m_AreResourcesDirty, "the same texture and buffer keep the sets");
		render::BindFragmentTextures(device, 0, &textures[1], 1);
		Check(bindings.m_AreResourcesDirty, "another texture marks the sets dirty");
		bindings.m_AreResourcesDirty = false;
		render::BindFragmentStorageBuffers(device, 0, &buffers[1], 1);
		Check(bindings.m_AreResourcesDirty, "another buffer marks the sets dirty");
		// An empty handle compares equal to the slot the destroy emptied, so only the destroy itself can mark the sets.
		const render::TextureHandle noTexture{};
		bindings.m_AreResourcesDirty = false;
		render::DestroyTexture(device, textures[1]);
		render::BindFragmentTextures(device, 0, &noTexture, 1);
		Check(bindings.m_AreResourcesDirty, "destroying a bound texture marks the sets dirty");
		bindings.m_AreResourcesDirty = false;
		render::BindFragmentTextures(device, 0, &textures[1], 1);
		Check(bindings.m_AreResourcesDirty, "a destroyed texture bound again marks the sets dirty");
		const render::BufferHandle noBuffer{};
		bindings.m_AreResourcesDirty = false;
		render::DestroyBuffer(device, buffers[1]);
		render::BindFragmentStorageBuffers(device, 0, &noBuffer, 1);
		Check(bindings.m_AreResourcesDirty, "destroying a bound buffer marks the sets dirty");
		bindings.m_AreResourcesDirty = false;
		render::BindFragmentStorageBuffers(device, 0, &buffers[1], 1);
		Check(bindings.m_AreResourcesDirty, "a destroyed buffer bound again marks the sets dirty");
		const render::SamplerHandle sampler = render::CreateSampler(device, { .m_DebugName = "LimitsSampler" });
		render::BindFragmentTextures(device, 0, &textures[0], &sampler, 1);
		bindings.m_AreResourcesDirty = false;
		render::DestroySampler(device, sampler);
		Check(bindings.m_AreResourcesDirty, "destroying a bound sampler marks the sets dirty");
		render::DestroyTexture(device, textures[0]);
		render::DestroyBuffer(device, buffers[0]);
	}

	// Native Vulkan only: the read-write resources are bound for the whole compute pass, so destroying one must empty
	// its slot and mark the compute sets. The flag is cleared by hand where a dispatch would clear it.
	void CheckDestroyedReadWriteResourcesLeaveTheSets(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Destroyed read-write resources\n");
		const render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		render::vulkan::StageBindings& bindings = device.m_Vulkan->m_Stages[render::vulkan::STAGE_COMPUTE];
		const render::TextureHandle texture = render::CreateTexture
		(
			device,
			{
				.m_DebugName = "LimitsStorageTexture",
				.m_Width = TEXTURE_SIZE,
				.m_Height = TEXTURE_SIZE,
				.m_Format = render::TextureFormat::R32F,
				.m_IsComputeWritable = true,
			}
		);

		const render::BufferHandle buffer = render::CreateBuffer
		(
			device,
			{
				.m_DebugName = "LimitsStorageBuffer",
				.m_Size = BUFFER_BYTES,
				.m_Usage = render::BUFFER_USAGE_COMPUTE_WRITE,
			}
		);

		if (render::BeginFrame(device))
		{
			if (render::BeginComputePass(device, &texture, 1, &buffer, 1))
			{
				bindings.m_AreResourcesDirty = false;
				render::DestroyTexture(device, texture);
				Check(bindings.m_AreResourcesDirty, "destroying a read-write texture marks the compute sets dirty");

				Check(core::IsNullHandle(vk.m_ComputeReadWriteTextures[0]), "its read-write slot is empty");

				bindings.m_AreResourcesDirty = false;
				render::DestroyBuffer(device, buffer);
				Check(bindings.m_AreResourcesDirty, "destroying a read-write buffer marks the compute sets dirty");

				Check(core::IsNullHandle(vk.m_ComputeReadWrite[0]), "its read-write slot is empty");
				render::EndComputePass(device);
			}
			else
			{
				Check(false, "BeginComputePass");
			}

			Check(render::EndFrame(device, {}, nullptr), "frame submitted");
		}
		else
		{
			Check(false, "BeginFrame");
		}

		render::DestroyTexture(device, texture); // both do nothing when the checks above destroyed them
		render::DestroyBuffer(device, buffer);
	}

	// One particle more than one dispatch simulates, and a count whose buffer size wraps in 32 bits to a small one.
	// The shaders must be there, or the refusal could come from the missing blobs.
	void CheckTooManyParticlesAreRefused(render::Device& device)
	{
		std::printf("Particle capacity\n");
		char shaderDirectory[SHADER_DIRECTORY_CAPACITY];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		std::vector<u8> spirv;
		std::vector<u8> dxil;

		if (!render::ReadShaderBlobForBackend
		(
			shaderDirectory,
			"Particles",
			"CSReset",
			render::UsesSPIRVShaders(device),
			spirv,
			dxil
		))
		{
			ReportMissingShaderBlobs();

			return;
		}

		constexpr u32 REFUSED_CAPACITIES[] =
		{
			MAX_DISPATCH_GROUPS * render::PARTICLE_THREADS_PER_GROUP + 1,
			WRAPPING_PARTICLE_CAPACITY,
		};

		for (const u32 capacity : REFUSED_CAPACITIES)
		{
			render::ParticleSystem system;
			const bool isCreated = render::CreateParticles(system, device, { .m_Capacity = capacity }, shaderDirectory);

			Check(!isCreated && core::IsNullHandle(system.m_Particles), "too many particles are refused");

			render::DestroyParticles(system);
		}
	}

	// Native Vulkan only: outside a frame no compute pass can begin, so the step fails after the quad upload was queued.
	// The system must not count that as its first step, or the draw would read arguments no kernel wrote.
	void CheckFailedParticleStepIsNotDrawn(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Failed particle step\n");
		char shaderDirectory[SHADER_DIRECTORY_CAPACITY];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		std::vector<u8> spirv;
		std::vector<u8> dxil;

		if (!render::ReadShaderBlobForBackend
		(
			shaderDirectory,
			"Particles",
			"CSReset",
			render::UsesSPIRVShaders(device),
			spirv,
			dxil
		))
		{
			ReportMissingShaderBlobs();

			return;
		}

		render::ParticleSystem system;

		if (!render::CreateParticles(system, device, { .m_Capacity = render::PARTICLE_THREADS_PER_GROUP }, shaderDirectory))
		{
			Check(false, "particles created");

			return;
		}

		const size_t queuedBefore = device.m_PendingCopies.size();
		Check(!render::RecordParticles(system, 0.0f, false), "a step without a frame fails");
		Check(device.m_PendingCopies.size() == queuedBefore + 1, "its quad index upload stays pending");

		Check(!system.m_IsInitialized && system.m_Tick == 0, "the failed step is not the first step");

		if (render::BeginFrame(device))
		{
			Check(device.m_PendingCopies.empty(), "the next frame drops the pending upload");
			Check(render::RecordParticles(system, 0.0f, false), "a step inside a frame is recorded");
			Check(system.m_IsInitialized && system.m_Tick == 1, "it is the first step");
			Check(render::EndFrame(device, {}, nullptr), "frame submitted");
		}
		else
		{
			Check(false, "BeginFrame");
		}

		render::DestroyParticles(system);
	}

	// The Particles.hlsl kernel with PARTICLE_READ_WRITE_BUFFER_COUNT read-write buffers and one uniform slot.
	render::ComputePipelineDesc MakeResetPipelineDesc(const std::vector<u8>& spirv, const std::vector<u8>& dxil)
	{
		return
		{
			.m_DebugName = "LimitsComputePipeline",
			.m_EntryPoint = "CSReset",
			.m_Spirv = spirv.data(),
			.m_SpirvSize = static_cast<u32>(spirv.size()),
			.m_Dxil = dxil.data(),
			.m_DxilSize = static_cast<u32>(dxil.size()),
			.m_ReadWriteStorageBufferCount = PARTICLE_READ_WRITE_BUFFER_COUNT,
			.m_UniformBufferCount = 1,
		};
	}

	// Binding the compute pipeline already bound records nothing, so the compute sets stay clean; the slot and the
	// generation together decide "already bound". The flag is cleared by hand where a dispatch would clear it.
	void CheckBoundComputePipelineIsKept(render::Device& device, const char* shaderDirectory)
	{
		std::vector<u8> spirv;
		std::vector<u8> dxil;
		const bool usesSpirv = render::UsesSPIRVShaders(device);

		if (!render::ReadShaderBlobForBackend(shaderDirectory, "Particles", "CSReset", usesSpirv, spirv, dxil))
		{
			ReportMissingShaderBlobs();

			return;
		}

		const render::ComputePipelineDesc desc = MakeResetPipelineDesc(spirv, dxil);
		const render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		render::vulkan::StageBindings& bindings = device.m_Vulkan->m_Stages[render::vulkan::STAGE_COMPUTE];
		const render::ComputePipelineHandle first = render::CreateComputePipeline(device, desc);
		render::ComputePipelineHandle second;
		Check(!core::IsNullHandle(first), "compute pipeline created");
		const bool frameBegan = !core::IsNullHandle(first) && render::BeginFrame(device);

		if (!core::IsNullHandle(first))
		{
			Check(frameBegan, "BeginFrame");
		}

		if (frameBegan)
		{
			if (render::BeginComputePass(device, nullptr, 0, nullptr, 0))
			{
				render::BindComputePipeline(device, first);
				bindings.m_AreResourcesDirty = false;
				render::BindComputePipeline(device, first);
				Check(!bindings.m_AreResourcesDirty, "the same compute pipeline keeps the sets");
				render::DestroyComputePipeline(device, first);
				second = render::CreateComputePipeline(device, desc);
				Check
				(
					second.m_Index == first.m_Index && second.m_Generation != first.m_Generation,
					"the new compute pipeline takes the destroyed one's slot"
				);

				render::BindComputePipeline(device, second);
				Check
				(
					bindings.m_AreResourcesDirty &&
					vk.m_ComputePipelineGeneration == second.m_Generation,
					"a compute pipeline in a reused slot is bound"
				);

				render::EndComputePass(device);
			}
			else
			{
				Check(false, "BeginComputePass");
			}

			if (render::BeginComputePass(device, nullptr, 0, nullptr, 0))
			{
				bindings.m_AreResourcesDirty = false;
				render::BindComputePipeline(device, second);
				Check(bindings.m_AreResourcesDirty, "the first compute bind of a new pass is recorded");

				render::EndComputePass(device);
			}
			else
			{
				Check(false, "second BeginComputePass");
			}

			Check(render::EndFrame(device, {}, nullptr), "frame submitted");
		}

		render::DestroyComputePipeline(device, first); // does nothing when destroyed above
		render::DestroyComputePipeline(device, second);
	}

	// The same for the graphics pipeline, which the vertex and the fragment stage's sets both depend on.
	void CheckBoundGraphicsPipelineIsKept(render::Device& device, const char* shaderDirectory)
	{
		std::vector<u8> vertexSpirv;
		std::vector<u8> vertexDxil;
		std::vector<u8> fragmentSpirv;
		std::vector<u8> fragmentDxil;
		const bool usesSpirv = render::UsesSPIRVShaders(device);

		if (!render::ReadShaderBlobForBackend(shaderDirectory, "Particles", "VSParticle", usesSpirv, vertexSpirv, vertexDxil) ||
			!render::ReadShaderBlobForBackend
			(
				shaderDirectory,
				"Particles",
				"PSParticle",
				usesSpirv,
				fragmentSpirv,
				fragmentDxil
			))
		{
			ReportMissingShaderBlobs();

			return;
		}

		const render::ShaderHandle vertexShader = render::CreateShader
		(
			device,
			{
				.m_DebugName = "LimitsVertexShader",
				.m_Stage = render::ShaderStage::VERTEX,
				.m_EntryPoint = "VSParticle",
				.m_Spirv = vertexSpirv.data(),
				.m_SpirvSize = static_cast<u32>(vertexSpirv.size()),
				.m_Dxil = vertexDxil.data(),
				.m_DxilSize = static_cast<u32>(vertexDxil.size()),
				.m_StorageBufferCount = PARTICLE_VERTEX_BUFFER_COUNT,
				.m_UniformBufferCount = 1,
			}
		);

		const render::ShaderHandle fragmentShader = render::CreateShader
		(
			device,
			{
				.m_DebugName = "LimitsFragmentShader",
				.m_Stage = render::ShaderStage::FRAGMENT,
				.m_EntryPoint = "PSParticle",
				.m_Spirv = fragmentSpirv.data(),
				.m_SpirvSize = static_cast<u32>(fragmentSpirv.size()),
				.m_Dxil = fragmentDxil.data(),
				.m_DxilSize = static_cast<u32>(fragmentDxil.size()),
			}
		);

		render::GraphicsPipelineDesc desc;
		desc.m_DebugName = "LimitsGraphicsPipeline";
		desc.m_VertexShader = vertexShader;
		desc.m_FragmentShader = fragmentShader;
		desc.m_DepthFormat = render::TextureFormat::NONE; // the pass below has a colour target only
		desc.m_IsDepthTestEnabled = false;
		desc.m_IsDepthWriteEnabled = false;
		const render::TextureHandle target = CreateSmallTexture(device);
		render::RenderPassDesc passDesc;
		passDesc.m_DebugName = "LimitsPass";
		passDesc.m_ColorCount = 1;
		passDesc.m_Colors[0] = { .m_Texture = target };
		const render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		render::vulkan::StageBindings& vertexBindings = device.m_Vulkan->m_Stages[render::vulkan::STAGE_VERTEX];
		render::vulkan::StageBindings& fragmentBindings = device.m_Vulkan->m_Stages[render::vulkan::STAGE_FRAGMENT];
		const render::GraphicsPipelineHandle first = render::CreateGraphicsPipeline(device, desc);
		render::GraphicsPipelineHandle second;
		Check(!core::IsNullHandle(first), "graphics pipeline created");
		const bool frameBegan = !core::IsNullHandle(first) && render::BeginFrame(device);

		if (!core::IsNullHandle(first))
		{
			Check(frameBegan, "BeginFrame");
		}

		if (frameBegan)
		{
			if (render::BeginRenderPass(device, passDesc))
			{
				render::BindGraphicsPipeline(device, first);
				vertexBindings.m_AreResourcesDirty = false;
				fragmentBindings.m_AreResourcesDirty = false;
				render::BindGraphicsPipeline(device, first);
				Check
				(
					!vertexBindings.m_AreResourcesDirty && !fragmentBindings.m_AreResourcesDirty,
					"the same graphics pipeline keeps the sets"
				);

				render::DestroyGraphicsPipeline(device, first);
				second = render::CreateGraphicsPipeline(device, desc);
				Check
				(
					second.m_Index == first.m_Index && second.m_Generation != first.m_Generation,
					"the new graphics pipeline takes the destroyed one's slot"
				);

				render::BindGraphicsPipeline(device, second);
				Check
				(
					vertexBindings.m_AreResourcesDirty &&
					fragmentBindings.m_AreResourcesDirty &&
					vk.m_GraphicsPipelineGeneration == second.m_Generation,
					"a graphics pipeline in a reused slot is bound"
				);

				render::EndRenderPass(device);
			}
			else
			{
				Check(false, "BeginRenderPass");
			}

			if (render::BeginRenderPass(device, passDesc))
			{
				vertexBindings.m_AreResourcesDirty = false;
				fragmentBindings.m_AreResourcesDirty = false;
				render::BindGraphicsPipeline(device, second);
				Check
				(
					vertexBindings.m_AreResourcesDirty && fragmentBindings.m_AreResourcesDirty,
					"the first graphics bind of a new pass is recorded"
				);

				render::EndRenderPass(device);
			}
			else
			{
				Check(false, "second BeginRenderPass");
			}

			Check(render::EndFrame(device, {}, nullptr), "frame submitted");
		}

		render::DestroyGraphicsPipeline(device, first); // does nothing when destroyed above
		render::DestroyGraphicsPipeline(device, second);
		render::DestroyTexture(device, target);
		render::DestroyShader(device, vertexShader);
		render::DestroyShader(device, fragmentShader);
	}

	// Native Vulkan only: a bind that names a dead buffer must not leave the draws reading the one bound before it. The
	// draws have no indices or vertices, so only whether they are recorded is checked.
	void CheckBrokenBindsSkipDraws(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Broken binds\n");
		char shaderDirectory[SHADER_DIRECTORY_CAPACITY];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		std::vector<u8> spirv;
		std::vector<u8> dxil;

		if (!render::ReadShaderBlobForBackend
		(
			shaderDirectory,
			"Particles",
			"VSParticle",
			render::UsesSPIRVShaders(device),
			spirv,
			dxil
		))
		{
			ReportMissingShaderBlobs();

			return;
		}

		render::ParticleSystem particles; // only for its shaders and storage buffers

		if (!render::CreateParticles(particles, device, { .m_Capacity = render::PARTICLE_THREADS_PER_GROUP }, shaderDirectory))
		{
			Check(false, "particles created");

			return;
		}

		const render::BufferHandle live = render::CreateBuffer
		(
			device,
			{
				.m_DebugName = "LimitsLiveGeometry",
				.m_Size = BUFFER_BYTES,
				.m_Usage = render::BUFFER_USAGE_INDEX | render::BUFFER_USAGE_VERTEX,
			}
		);

		const render::BufferHandle dead = CreateSmallBuffer(device);
		render::DestroyBuffer(device, dead);
		const render::TextureHandle target = CreateSmallTexture(device);
		render::RenderPassDesc passDesc;
		passDesc.m_DebugName = "LimitsBrokenBindPass";
		passDesc.m_ColorCount = 1;
		passDesc.m_Colors[0] = { .m_Texture = target };
		render::GraphicsPipelineDesc pipelineDesc;
		pipelineDesc.m_DebugName = "LimitsBrokenBindPipeline";
		pipelineDesc.m_VertexShader = particles.m_VertexShader;
		pipelineDesc.m_FragmentShader = particles.m_FragmentShader;
		pipelineDesc.m_DepthFormat = render::TextureFormat::NONE;
		pipelineDesc.m_IsDepthTestEnabled = false;
		pipelineDesc.m_IsDepthWriteEnabled = false;
		// no vertex input
		const render::GraphicsPipelineHandle pipeline = render::CreateGraphicsPipeline(device, pipelineDesc);

		// The same shaders with vertex slot 0 declared, so that this pipeline reads the slot.
		pipelineDesc.m_DebugName = "LimitsBrokenSlotPipeline";
		pipelineDesc.m_Slots[0] = { .m_Stride = UNIFORM_BYTES };
		pipelineDesc.m_SlotCount = 1;
		const render::GraphicsPipelineHandle slotPipeline = render::CreateGraphicsPipeline(device, pipelineDesc);

		if (render::BeginFrame(device))
		{
			if (render::BeginRenderPass(device, passDesc))
			{
				const render::BufferHandle storage[2] = { particles.m_Particles, particles.m_LiveIndices };
				const u8 constants[UNIFORM_BYTES] = {};
				render::BindGraphicsPipeline(device, slotPipeline);
				render::PushVertexUniforms(device, 0, constants, sizeof constants);
				render::BindVertexStorageBuffers(device, 0, storage, 2);
				render::BindVertexBuffers(device, 0, &live, 1, nullptr);
				const auto isDrawRecorded = [&device](bool isIndexed)
				{
					const u32 before = device.m_DrawCallsThisFrame;

					if (isIndexed)
					{
						render::DrawIndexed(device, 0, 0, 0, 0, 0);
					}
					else
					{
						render::Draw(device, 0, 0, 0, 0);
					}

					return device.m_DrawCallsThisFrame != before;
				};

				render::BindIndexBuffer(device, live, render::IndexType::UINT16);
				Check(isDrawRecorded(true), "a draw after good binds is recorded");
				render::BindIndexBuffer(device, dead, render::IndexType::UINT16);
				Check(!isDrawRecorded(true), "a dead index buffer stops indexed draws");
				Check(isDrawRecorded(false), "a draw without indices still runs");
				render::BindIndexBuffer(device, live, render::IndexType::UINT16);
				Check(isDrawRecorded(true), "a good index buffer lets them run again");
				render::BindVertexBuffers(device, 0, &dead, 1, nullptr);
				render::BindIndexBuffer(device, live, render::IndexType::UINT16);
				Check
				(
					!isDrawRecorded(true) && !isDrawRecorded(false),
					"a dead vertex buffer stops the draws of a pipeline that reads it"
				);

				render::BindGraphicsPipeline(device, pipeline);
				Check
				(
					isDrawRecorded(true) && isDrawRecorded(false),
					"a dead vertex buffer leaves a pipeline without vertex input drawing"
				);

				render::BindGraphicsPipeline(device, slotPipeline);
				render::BindVertexBuffers(device, 0, &live, 1, nullptr);
				Check(isDrawRecorded(true), "a good vertex buffer lets them run again");

				// The command buffer keeps the earlier buffers across passes, so a failed bind still counts in the next one.
				render::BindVertexBuffers(device, 0, &dead, 1, nullptr);
				render::BindIndexBuffer(device, dead, render::IndexType::UINT16);
				render::EndRenderPass(device);

				if (render::BeginRenderPass(device, passDesc))
				{
					render::BindGraphicsPipeline(device, slotPipeline);
					render::BindVertexStorageBuffers(device, 0, storage, 2);
					Check(!isDrawRecorded(false), "a dead vertex buffer still stops draws in the next pass");

					render::BindGraphicsPipeline(device, pipeline);
					Check(isDrawRecorded(false), "a draw without vertex input runs in the next pass");

					render::BindGraphicsPipeline(device, slotPipeline);
					render::BindVertexBuffers(device, 0, &live, 1, nullptr);
					Check(isDrawRecorded(false), "a good vertex buffer lets draws without indices run");

					Check(!isDrawRecorded(true), "a dead index buffer still stops indexed draws in the next pass");

					render::BindIndexBuffer(device, live, render::IndexType::UINT16);
					Check(isDrawRecorded(true), "a good index buffer lets indexed draws run");
					render::EndRenderPass(device);
				}
				else
				{
					Check(false, "second BeginRenderPass");
				}
			}
			else
			{
				Check(false, "BeginRenderPass");
			}

			Check(render::EndFrame(device, {}, nullptr), "frame submitted");
		}
		else
		{
			Check(false, "BeginFrame");
		}

		render::DestroyGraphicsPipeline(device, slotPipeline);
		render::DestroyGraphicsPipeline(device, pipeline);
		render::DestroyTexture(device, target);
		render::DestroyBuffer(device, live);
		render::DestroyParticles(particles);
	}

	// Native Vulkan only: the early return of the two pipeline binds.
	void CheckBoundPipelinesAreKept(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Bound pipelines\n");
		char shaderDirectory[SHADER_DIRECTORY_CAPACITY];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		CheckBoundComputePipelineIsKept(device, shaderDirectory);
		CheckBoundGraphicsPipelineIsKept(device, shaderDirectory);
	}

	// One frame of DISTINCT_SET_COUNT compute passes, each with its own pair of read-write buffers, so each dispatch
	// asks for another resource set. The dispatches have no work groups: only the sets and the barriers are recorded.
	bool RecordDistinctSets
	(
		render::Device& device,
		render::ComputePipelineHandle pipeline,
		const std::vector<render::BufferHandle>& buffers
	)
	{
		if (!render::BeginFrame(device))
		{
			return false;
		}

		bool areRecorded = true;

		for (u32 i = 0; i < DISTINCT_SET_COUNT; ++i)
		{
			const render::BufferHandle bound[PARTICLE_READ_WRITE_BUFFER_COUNT] =
			{
				buffers[i % DISTINCT_BUFFER_COUNT],
				buffers[i / DISTINCT_BUFFER_COUNT],
				buffers[0],
				buffers[0],
			};

			if (!render::BeginComputePass(device, nullptr, 0, bound, PARTICLE_READ_WRITE_BUFFER_COUNT))
			{
				areRecorded = false;
				break;
			}

			render::BindComputePipeline(device, pipeline);
			render::Dispatch(device, 0, 0, 0);
			render::EndComputePass(device);
		}

		return render::EndFrame(device, {}, nullptr) && areRecorded;
	}

	// The per-frame descriptor pools of every frame slot together.
	std::size_t CountFramePools(const render::vulkan::VulkanDevice& vk)
	{
		std::size_t count = 0;

		for (const render::vulkan::VulkanFrameSlot& slot : vk.m_FrameSlots)
		{
			count += slot.m_FramePools.size();
		}

		return count;
	}

	// Native Vulkan only: more distinct resource sets than the cache holds, in one frame and again in later ones.
	void CheckDescriptorSetCacheStaysBounded(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Descriptor-set cache\n");
		char shaderDirectory[SHADER_DIRECTORY_CAPACITY];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		std::vector<u8> spirv;
		std::vector<u8> dxil;
		const bool usesSpirv = render::UsesSPIRVShaders(device);

		if (!render::ReadShaderBlobForBackend(shaderDirectory, "Particles", "CSReset", usesSpirv, spirv, dxil))
		{
			ReportMissingShaderBlobs();

			return;
		}

		const render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const render::ComputePipelineHandle pipeline =
			render::CreateComputePipeline(device, MakeResetPipelineDesc(spirv, dxil));

		std::vector<render::BufferHandle> buffers;

		for (u32 i = 0; i < DISTINCT_BUFFER_COUNT; ++i)
		{
			buffers.push_back(render::CreateBuffer
			(
				device,
				{
					.m_DebugName = "LimitsCacheBuffer",
					.m_Size = BUFFER_BYTES,
					.m_Usage = render::BUFFER_USAGE_COMPUTE_WRITE,
				}
			));
		}

		Check(RecordDistinctSets(device, pipeline, buffers), "a frame with more sets than the cache holds");

		const u32 cachedCount = render::GetCachedSetCount(vk.m_DescriptorSetCache);
		Check(cachedCount <= render::vulkan::CACHED_DESCRIPTOR_SETS, "the cache stays within its capacity");
		Check(device.m_DescriptorSetCacheMissesThisFrame == DISTINCT_SET_COUNT, "every distinct set is a miss");

		// Every frame slot has pools of its own: each of the others records the frame once before the pools are counted.
		for (u32 slot = 1; slot < render::GetFrameSlotCount(device); ++slot)
		{
			Check(RecordDistinctSets(device, pipeline, buffers), "the same frame in another slot");
		}

		const std::size_t poolCount = CountFramePools(vk);
		Check(RecordDistinctSets(device, pipeline, buffers), "the same frame again");
		Check(device.m_DescriptorSetCacheHitsThisFrame == cachedCount, "every cached set is hit");
		Check(render::GetCachedSetCount(vk.m_DescriptorSetCache) == cachedCount, "the cache did not grow");
		Check(CountFramePools(vk) == poolCount, "the repeated frame creates no descriptor pool");

		for (const render::BufferHandle buffer : buffers)
		{
			render::DestroyBuffer(device, buffer);
		}

		// Every set names a buffer destroyed just now.
		Check(render::BeginFrame(device) && render::EndFrame(device, {}, nullptr), "the frame after the destroys");
		Check(render::GetCachedSetCount(vk.m_DescriptorSetCache) == 0, "destroyed buffers leave no cached set");

		render::DestroyComputePipeline(device, pipeline);
	}

	// The DeviceLimitsTest.hlsl kernel: one read-write buffer and one uniform slot.
	render::ComputePipelineDesc MakeCopyPipelineDesc(const std::vector<u8>& spirv, const std::vector<u8>& dxil)
	{
		return
		{
			.m_DebugName = "LimitsCopyPipeline",
			.m_EntryPoint = "CSCopyConstants",
			.m_Spirv = spirv.data(),
			.m_SpirvSize = static_cast<u32>(spirv.size()),
			.m_Dxil = dxil.data(),
			.m_DxilSize = static_cast<u32>(dxil.size()),
			.m_ReadWriteStorageBufferCount = 1,
			.m_UniformBufferCount = 1,
		};
	}

	// True while `buffer` is queued to be destroyed after the open frame's wait.
	bool IsWaitingForDestroy(const render::vulkan::VulkanDevice& vk, VkBuffer buffer)
	{
		for (const render::vulkan::DeferredDestroy& item : vk.m_DeferredDestroys)
		{
			if (item.m_Buffer == buffer)
			{
				return true;
			}
		}

		return false;
	}

	// One frame that pushes more uniform data than the ring holds at creation, and then a push that no ring could hold.
	// Before those pushes it records a copy of its first compute constants (counted up from `firstConstant`) into
	// `buffer`. The GPU runs that copy after the frame is submitted, so after any growth, and it must still find the
	// constants in the ring they were pushed into; the buffer is read back and checked when the frame has ended.
	bool RecordRingOverflow
	(
		render::Device& device,
		render::ComputePipelineHandle copyPipeline,
		render::ComputePipelineHandle pipeline,
		render::BufferHandle buffer,
		render::BufferHandle lateBuffer,
		u32 firstConstant
	)
	{
		if (!render::BeginFrame(device))
		{
			return false;
		}

		const render::BufferHandle bound[PARTICLE_READ_WRITE_BUFFER_COUNT] =
		{
			buffer,
			buffer,
			buffer,
			buffer,
		};

		if (!render::BeginComputePass(device, nullptr, 0, bound, PARTICLE_READ_WRITE_BUFFER_COUNT))
		{
			render::EndFrame(device, {}, nullptr);

			return false;
		}

		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		// The ring of this frame's slot; a growth or rollover changes what it refers to.
		const render::vulkan::FrameDataRing& ring = render::vulkan::GetCurrentFrameDataRing(vk);
		const render::vulkan::StageBindings& vertexBindings = vk.m_Stages[render::vulkan::STAGE_VERTEX];
		const render::vulkan::StageBindings& computeBindings = vk.m_Stages[render::vulkan::STAGE_COMPUTE];
		const std::vector<u8> section(render::vulkan::UNIFORM_SECTION_BYTES, FILLING_UNIFORM_BYTE);
		const u32 sectionSize = static_cast<u32>(section.size());
		u32 earlyConstants[COPIED_CONSTANT_COUNT];

		for (u32 i = 0; i < COPIED_CONSTANT_COUNT; ++i)
		{
			earlyConstants[i] = firstConstant + i;
		}

		const VkBuffer startRing = ring.m_Buffer;
		render::PushVertexUniforms(device, 0, &KEPT_UNIFORM_VALUE, sizeof KEPT_UNIFORM_VALUE);
		render::PushComputeUniforms(device, 0, earlyConstants, sizeof earlyConstants);
		render::BindComputePipeline(device, copyPipeline);
		render::Dispatch(device, 1, 1, 1); // binds the uniform set of the ring the frame began with
		render::BindComputePipeline(device, pipeline);

		for (u32 i = 0; i < RING_OVERFLOW_PUSH_COUNT; ++i)
		{
			render::PushComputeUniforms(device, 0, section.data(), sectionSize);
		}

		render::Dispatch(device, 0, 0, 0);
		const u8* kept = ring.m_Memory + vertexBindings.m_UniformOffsets[0];
		const u8* last = ring.m_Memory + computeBindings.m_UniformOffsets[0];
		Check
		(
			std::memcmp(kept, &KEPT_UNIFORM_VALUE, sizeof KEPT_UNIFORM_VALUE) == 0,
			"a slot pushed before the growth keeps its data"
		);

		Check(std::memcmp(last, section.data(), section.size()) == 0, "the last push is in the ring");

		Check(computeBindings.m_LostUniformSlots == 0, "no push is lost");

		// The copy read back below cannot show an early destroy by itself, because freed memory can keep its bytes.
		if (ring.m_Buffer != startRing)
		{
			Check(IsWaitingForDestroy(vk, startRing), "a replaced ring waits for the end of the frame");
		}

		render::FrameStats beforeRollover;
		render::CopyFrameDataStats(device, beforeRollover);
		const u32 frameSlot = render::GetCurrentFrameSlot(device);
		const u32 peakBeforeRollover = beforeRollover.m_FrameDataPeakBytes[frameSlot];
		Check(peakBeforeRollover == vk.m_FrameDataOffset, "frame-data peak records the occupied bytes before rollover");

		Check(beforeRollover.m_FrameDataCapacityBytes[frameSlot] == ring.m_Capacity, "frame-data capacity is reported");

		const VkBuffer oldBuffer = ring.m_Buffer;
		const u32 oldCapacity = ring.m_Capacity;
		vk.m_FrameDataOffset = render::vulkan::MAX_FRAME_DATA_RING_BYTES;
		render::PushComputeUniforms(device, 0, section.data(), sectionSize);
		Check(ring.m_Buffer != oldBuffer, "rollover replaces the ring buffer");
		Check(ring.m_Capacity == oldCapacity, "rollover keeps the ring capacity");
		Check(computeBindings.m_LostUniformSlots == 0, "rollover loses no slot");
		Check(IsWaitingForDestroy(vk, oldBuffer), "the old ring waits for the frame");
		kept = ring.m_Memory + vertexBindings.m_UniformOffsets[0];
		last = ring.m_Memory + computeBindings.m_UniformOffsets[0];
		Check(std::memcmp(kept, &KEPT_UNIFORM_VALUE, sizeof KEPT_UNIFORM_VALUE) == 0, "rollover keeps vertex data");

		Check(std::memcmp(last, section.data(), section.size()) == 0, "rollover keeps the compute section");

		Check(vk.m_FrameDataOffset <= ring.m_Capacity, "rollover offset stays in the ring");
		render::FrameStats afterRollover;
		render::CopyFrameDataStats(device, afterRollover);
		Check
		(
			afterRollover.m_FrameDataPeakBytes[frameSlot] == std::max(peakBeforeRollover, vk.m_FrameDataOffset),
			"frame-data peak survives rollover"
		);

		Check(afterRollover.m_FrameDataRollovers[frameSlot] == 1u, "frame-data stats count the rollover");

		Check
		(
			afterRollover.m_FrameDataLifetimePeakBytes >= afterRollover.m_FrameDataPeakBytes[frameSlot] &&
			afterRollover.m_FrameDataLifetimePeakCapacityBytes >= oldCapacity &&
			afterRollover.m_FrameDataLifetimePeakRollovers >= 1u,
			"frame-data lifetime peaks include the rollover"
		);

		render::Dispatch(device, 0, 0, 0);
		render::EndComputePass(device);

		const render::BufferHandle lateBound[PARTICLE_READ_WRITE_BUFFER_COUNT] =
		{
			lateBuffer,
			lateBuffer,
			lateBuffer,
			lateBuffer,
		};

		if (!render::BeginComputePass(device, nullptr, 0, lateBound, PARTICLE_READ_WRITE_BUFFER_COUNT))
		{
			render::EndFrame(device, {}, nullptr);

			return false;
		}

		u32 lateConstants[COPIED_CONSTANT_COUNT];

		for (u32 i = 0; i < COPIED_CONSTANT_COUNT; ++i)
		{
			lateConstants[i] = firstConstant + i + LATE_CONSTANT_DIFFERENCE;
		}

		render::PushComputeUniforms(device, 0, lateConstants, sizeof lateConstants);
		vk.m_FrameDataOffset = render::vulkan::MAX_FRAME_DATA_RING_BYTES;
		render::PushVertexUniforms(device, 0, &KEPT_UNIFORM_VALUE, sizeof KEPT_UNIFORM_VALUE);
		render::BindComputePipeline(device, copyPipeline);
		render::Dispatch(device, 1, 1, 1);
		render::EndComputePass(device);
		std::vector<u8> copied;
		std::vector<u8> lateCopied;
		render::QueueBufferReadback(device, buffer, sizeof earlyConstants, &copied);
		render::QueueBufferReadback(device, lateBuffer, sizeof lateConstants, &lateCopied);
		const bool isSubmitted = render::EndFrame(device, {}, nullptr);
		Check
		(
			lateCopied.size() == sizeof lateConstants &&
			std::memcmp(lateCopied.data(), lateConstants, sizeof lateConstants) == 0,
			"the dispatch after rollover read its late constants"
		);

		Check
		(
			copied.size() == sizeof earlyConstants &&
			std::memcmp(copied.data(), earlyConstants, sizeof earlyConstants) == 0,
			"the dispatch recorded first read its constants"
		);

		return isSubmitted;
	}

	void CheckLostFrameDataPush(render::Device& device, render::ComputePipelineHandle pipeline, render::BufferHandle buffer)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

		if (!render::BeginFrame(device))
		{
			Check(false, "lost frame-data setup begins");

			return;
		}

		const render::BufferHandle bound[PARTICLE_READ_WRITE_BUFFER_COUNT] =
		{
			buffer,
			buffer,
			buffer,
			buffer,
		};

		if (!render::BeginComputePass(device, nullptr, 0, bound, PARTICLE_READ_WRITE_BUFFER_COUNT))
		{
			render::EndFrame(device, {}, nullptr);
			Check(false, "lost frame-data compute pass begins");

			return;
		}

		render::vulkan::FrameDataRing& ring = render::vulkan::GetCurrentFrameDataRing(vk);
		const VkBuffer oldBuffer = ring.m_Buffer;
		const u32 savedCapacity = ring.m_Capacity;
		ring.m_Capacity = render::vulkan::UNIFORM_SECTION_BYTES;
		vk.m_FrameDataOffset = render::vulkan::MAX_FRAME_DATA_RING_BYTES;
		const u32 uniform = 1;
		render::PushComputeUniforms(device, 0, &uniform, sizeof uniform);
		Check
		(
			vk.m_Stages[render::vulkan::STAGE_COMPUTE].m_LostUniformSlots == 1u,
			"an impossible rollover marks its slot lost"
		);

		Check(ring.m_Buffer == oldBuffer, "a failed replacement keeps the ring buffer");
		ring.m_Capacity = savedCapacity;

		// Real rollovers use the frame's limit; a push after the limit is lost although the ring could be replaced.
		for (u32 rollover = 0; rollover < render::vulkan::MAX_FRAME_DATA_ROLLOVERS; ++rollover)
		{
			const VkBuffer previousBuffer = ring.m_Buffer;
			const u32 previousRolloverCount = vk.m_FrameDataRolloverCount;
			vk.m_FrameDataOffset = render::vulkan::MAX_FRAME_DATA_RING_BYTES;
			render::PushVertexUniforms(device, 0, &uniform, sizeof uniform);
			Check(vk.m_Stages[render::vulkan::STAGE_VERTEX].m_LostUniformSlots == 0u, "a permitted rollover loses no push");

			Check(ring.m_Buffer != previousBuffer, "a permitted rollover replaces the ring buffer");
			Check
			(
				vk.m_FrameDataRolloverCount == previousRolloverCount + 1,
				"a permitted rollover increments the frame counter"
			);
		}

		const VkBuffer lastBuffer = ring.m_Buffer;
		const u32 offsetAfterRollovers = vk.m_FrameDataOffset;
		vk.m_FrameDataOffset = render::vulkan::MAX_FRAME_DATA_RING_BYTES;
		render::PushVertexUniforms(device, 0, &uniform, sizeof uniform);
		Check(vk.m_Stages[render::vulkan::STAGE_VERTEX].m_LostUniformSlots == 1u, "a push past the last rollover is lost");

		Check(ring.m_Buffer == lastBuffer, "no ring is replaced past the last rollover");
		// The offset of the last ring, which a rollover changed from the one the frame started with.
		vk.m_FrameDataOffset = offsetAfterRollovers;
		render::BindComputePipeline(device, pipeline);
		render::Dispatch(device, 0, 0, 0);
		render::PushComputeUniforms(device, 0, &uniform, sizeof uniform);
		Check(vk.m_Stages[render::vulkan::STAGE_COMPUTE].m_LostUniformSlots == 0, "a later fitting push clears the lost mark");

		render::EndComputePass(device);
		Check(!render::EndFrame(device, {}, nullptr), "a frame with a lost uniform push returns false");
		Check(render::BeginFrame(device), "the next frame begins");
		Check(vk.m_FrameDataRolloverCount == 0u, "the next frame resets the rollover counter");
		render::FrameStats resetStats;
		render::CopyFrameDataStats(device, resetStats);
		const u32 resetSlot = render::GetCurrentFrameSlot(device);
		Check
		(
			resetStats.m_FrameDataPeakBytes[resetSlot] == 0u &&
			resetStats.m_FrameDataRollovers[resetSlot] == 0u,
			"a reused frame slot resets its frame-data counters"
		);

		Check
		(
			resetStats.m_FrameDataLifetimePeakRollovers >= render::vulkan::MAX_FRAME_DATA_ROLLOVERS,
			"frame-data lifetime rollover peak survives the next frame"
		);

		if (render::BeginComputePass(device, nullptr, 0, bound, PARTICLE_READ_WRITE_BUFFER_COUNT))
		{
			const render::vulkan::FrameDataRing& nextRing = render::vulkan::GetCurrentFrameDataRing(vk);
			const VkBuffer previousBuffer = nextRing.m_Buffer;
			vk.m_FrameDataOffset = render::vulkan::MAX_FRAME_DATA_RING_BYTES;
			render::PushComputeUniforms(device, 0, &uniform, sizeof uniform);
			Check(vk.m_Stages[render::vulkan::STAGE_COMPUTE].m_LostUniformSlots == 0u, "the next frame permits a rollover");

			Check(nextRing.m_Buffer != previousBuffer, "the next frame rollover replaces the ring buffer");

			Check(vk.m_FrameDataRolloverCount == 1u, "the next frame counts its rollover");
			render::EndComputePass(device);
		}
		else
		{
			Check(false, "the next frame compute pass begins");
		}

		Check(render::EndFrame(device, {}, nullptr), "the next frame returns true");
	}

	// More rollovers in one frame than MAX_FRAME_DATA_ROLLOVERS, one in each pass: a pass that begins after a rollover submits
	// the recorded work, waits for it and frees the replaced rings, so the count starts again, no push is lost and
	// EndFrame returns true.
	void CheckRolloversAcrossPasses
	(
		render::Device& device,
		render::ComputePipelineHandle copyPipeline,
		render::BufferHandle buffer
	)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

		if (!render::BeginFrame(device))
		{
			Check(false, "the frame with a rollover per pass begins");

			return;
		}

		constexpr u32 PASS_COUNT = render::vulkan::MAX_FRAME_DATA_ROLLOVERS + 1;
		const render::BufferHandle bound[PARTICLE_READ_WRITE_BUFFER_COUNT] =
		{
			buffer,
			buffer,
			buffer,
			buffer,
		};

		u32 constants[COPIED_CONSTANT_COUNT] = {};
		bool isEveryPushKept = true;
		bool isEveryRingReplaced = true;
		u32 highestRolloverCount = 0;

		for (u32 pass = 0; pass < PASS_COUNT; ++pass)
		{
			if (!render::BeginComputePass(device, nullptr, 0, bound, PARTICLE_READ_WRITE_BUFFER_COUNT))
			{
				Check(false, "a compute pass of the frame with a rollover per pass begins");
				render::EndFrame(device, {}, nullptr);

				return;
			}

			for (u32 i = 0; i < COPIED_CONSTANT_COUNT; ++i)
			{
				constants[i] = ACROSS_PASSES_CONSTANT + pass * ACROSS_PASSES_STEP + i;
			}

			const VkBuffer ringBefore = render::vulkan::GetCurrentFrameDataRing(vk).m_Buffer;
			// the ring is full: this push rolls it over
			vk.m_FrameDataOffset = render::vulkan::MAX_FRAME_DATA_RING_BYTES;
			render::PushComputeUniforms(device, 0, constants, sizeof constants);
			isEveryPushKept = isEveryPushKept && vk.m_Stages[render::vulkan::STAGE_COMPUTE].m_LostUniformSlots == 0;
			isEveryRingReplaced = isEveryRingReplaced && render::vulkan::GetCurrentFrameDataRing(vk).m_Buffer != ringBefore;
			highestRolloverCount = std::max(highestRolloverCount, vk.m_FrameDataRolloverCount);
			render::BindComputePipeline(device, copyPipeline);
			render::Dispatch(device, 1, 1, 1);
			render::EndComputePass(device);
		}

		std::vector<u8> copied;
		render::QueueBufferReadback(device, buffer, sizeof constants, &copied);
		Check(isEveryPushKept, "a rollover in each pass loses no push");
		Check(isEveryRingReplaced, "each pass rolls the ring over");
		Check(highestRolloverCount == 1u, "a pass after a rollover starts the frame's rollover count again");

		Check(render::EndFrame(device, {}, nullptr), "the frame with a rollover per pass returns true");
		Check
		(
			copied.size() == sizeof constants &&
			std::memcmp(copied.data(), constants, sizeof constants) == 0,
			"the last pass's dispatch read its constants"
		);
	}

	// Native Vulkan only: the frame-data ring grows, rolls over at the same size, and reports an irrecoverable lost push.
	void CheckFrameDataRingGrows(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Frame-data ring\n");
		char shaderDirectory[SHADER_DIRECTORY_CAPACITY];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		std::vector<u8> spirv;
		std::vector<u8> dxil;
		std::vector<u8> copySpirv;
		std::vector<u8> copyDxil;
		const bool usesSpirv = render::UsesSPIRVShaders(device);

		if (!render::ReadShaderBlobForBackend(shaderDirectory, "Particles", "CSReset", usesSpirv, spirv, dxil) ||
			!render::ReadShaderBlobForBackend
			(
				shaderDirectory,
				"DeviceLimitsTest",
				"CSCopyConstants",
				usesSpirv,
				copySpirv,
				copyDxil
			))
		{
			ReportMissingShaderBlobs();

			return;
		}

		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const render::ComputePipelineHandle pipeline =
			render::CreateComputePipeline(device, MakeResetPipelineDesc(spirv, dxil));

		const render::ComputePipelineHandle copyPipeline =
			render::CreateComputePipeline(device, MakeCopyPipelineDesc(copySpirv, copyDxil));

		const render::BufferHandle buffer = render::CreateBuffer
		(
			device,
			{
				.m_DebugName = "LimitsRingBuffer",
				.m_Size = BUFFER_BYTES,
				.m_Usage = render::BUFFER_USAGE_COMPUTE_WRITE,
			}
		);

		const render::BufferHandle lateBuffer = render::CreateBuffer
		(
			device,
			{
				.m_DebugName = "LimitsLateRingBuffer",
				.m_Size = BUFFER_BYTES,
				.m_Usage = render::BUFFER_USAGE_COMPUTE_WRITE,
			}
		);

		// Each frame slot has a ring of its own: one overflowing frame per slot grows it and leaves the others.
		const u32 slotCount = render::GetFrameSlotCount(device);
		u32 grownCapacity = 0;

		for (u32 frame = 0; frame < slotCount; ++frame)
		{
			VkBuffer ringsBefore[render::FRAME_SLOT_COUNT] = {};

			for (u32 slot = 0; slot < slotCount; ++slot)
			{
				ringsBefore[slot] = vk.m_FrameSlots[slot].m_FrameData.m_Buffer;
			}

			const u32 firstConstant = GROWING_FRAME_CONSTANT + frame * GROWING_FRAME_STEP;
			Check
			(
				RecordRingOverflow(device, copyPipeline, pipeline, buffer, lateBuffer, firstConstant),
				"a frame with more uniform data than the ring holds"
			);

			const u32 recordedSlot = render::GetCurrentFrameSlot(device);
			grownCapacity = render::vulkan::GetCurrentFrameDataRing(vk).m_Capacity;
			Check(grownCapacity > render::vulkan::FRAME_DATA_RING_BYTES, "the ring grew");
			bool areOtherRingsKept = true;

			for (u32 slot = 0; slot < slotCount; ++slot)
			{
				const bool isKept = vk.m_FrameSlots[slot].m_FrameData.m_Buffer == ringsBefore[slot];
				areOtherRingsKept = areOtherRingsKept && (slot == recordedSlot || isKept);
			}

			Check(areOtherRingsKept, "growth and rollover leave the other slots' rings");
		}

		Check
		(
			RecordRingOverflow(device, copyPipeline, pipeline, buffer, lateBuffer, REPEATED_FRAME_CONSTANT),
			"the same frame again"
		);

		Check
		(
			render::vulkan::GetCurrentFrameDataRing(vk).m_Capacity == grownCapacity,
			"the repeated frame keeps the ring capacity"
		);

		CheckLostFrameDataPush(device, pipeline, buffer);
		CheckRolloversAcrossPasses(device, copyPipeline, buffer);
		render::DestroyBuffer(device, lateBuffer);
		render::DestroyBuffer(device, buffer);
		render::DestroyComputePipeline(device, pipeline);
		render::DestroyComputePipeline(device, copyPipeline);
	}

	// What one frame of the frame slot data section writes: an upload copies m_Constants into m_Uploaded, and a dispatch
	// copies the same values, pushed as uniforms, into m_Dispatched.
	struct SlotDataFrame
	{
		render::BufferHandle m_Uploaded;
		render::BufferHandle m_Dispatched;
		u32 m_Constants[COPIED_CONSTANT_COUNT] = {};
		std::vector<u8> m_UploadedCopy;
		std::vector<u8> m_DispatchedCopy;
	};

	// Records the frame's upload and dispatch into the open frame; false when one is refused.
	bool RecordSlotData(render::Device& device, render::ComputePipelineHandle copyPipeline, const SlotDataFrame& frame)
	{
		const u32 size = static_cast<u32>(sizeof frame.m_Constants);
		const bool isUploaded = render::UploadToBuffer(device, frame.m_Uploaded, 0, frame.m_Constants, size);

		render::FlushUploads(device);

		if (!render::BeginComputePass(device, &frame.m_Dispatched, 1))
		{
			return false;
		}

		render::PushComputeUniforms(device, 0, frame.m_Constants, size);
		render::BindComputePipeline(device, copyPipeline);
		render::Dispatch(device, 1, 1, 1);
		render::EndComputePass(device);

		return isUploaded;
	}

	// Ends and submits a command buffer that was left recording, and waits until the GPU has run it. EndFrame waits for
	// the frame it submits, so this is how a frame runs after the next one was recorded.
	bool SubmitAndWait(const render::vulkan::VulkanDevice& vk, VkCommandBuffer commandBuffer)
	{
		if (vkEndCommandBuffer(commandBuffer) != VK_SUCCESS)
		{
			return false;
		}

		// Filled member by member: this file keeps the warning about initializers that leave members out.
		VkCommandBufferSubmitInfo commandInfo = {};
		commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
		commandInfo.commandBuffer = commandBuffer;
		VkSubmitInfo2 submit = {};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
		submit.commandBufferInfoCount = 1;
		submit.pCommandBufferInfos = &commandInfo;

		return vkQueueSubmit2(vk.m_Graphics.m_Queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS &&
			vkQueueWaitIdle(vk.m_Graphics.m_Queue) == VK_SUCCESS;
	}

	bool HoldsConstants(const std::vector<u8>& copied, const u32 (&constants)[COPIED_CONSTANT_COUNT])
	{
		return copied.size() == sizeof constants &&
			std::memcmp(copied.data(), constants, sizeof constants) == 0;
	}

	// Records the first frame, then the second one, and only then runs the first. With rings the two shared, the second
	// frame's writes would be what the first frame reads.
	void RunSlotDataFrames
	(
		render::Device& device,
		render::ComputePipelineHandle copyPipeline,
		SlotDataFrame (&frames)[SLOT_DATA_FRAME_COUNT]
	)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const bool isFirstRecorded = render::BeginFrame(device) && RecordSlotData(device, copyPipeline, frames[0]);

		Check(isFirstRecorded, "the first frame is recorded");

		if (!isFirstRecorded)
		{
			return;
		}

		const u32 firstSlot = render::GetCurrentFrameSlot(device);
		const VkCommandBuffer firstCommandBuffer = vk.m_CommandBuffer;
		// EndFrame does not submit this frame, so its pushes are flushed here (FlushUploads has flushed its uploads).
		render::vulkan::FlushMapped(vk, render::vulkan::GetCurrentFrameDataRing(vk).m_Allocation, 0, vk.m_FrameDataOffset);

		const bool isSecondRecorded = render::BeginFrame(device) && RecordSlotData(device, copyPipeline, frames[1]);

		Check(isSecondRecorded, "the second frame is recorded before the first one ran");

		if (!isSecondRecorded)
		{
			return;
		}

		Check(render::GetCurrentFrameSlot(device) != firstSlot, "the second frame uses the other slot");
		Check(SubmitAndWait(vk, firstCommandBuffer), "the first frame is submitted and waited for");

		for (SlotDataFrame& frame : frames)
		{
			const u32 size = static_cast<u32>(sizeof frame.m_Constants);
			render::QueueBufferReadback(device, frame.m_Uploaded, size, &frame.m_UploadedCopy);
			render::QueueBufferReadback(device, frame.m_Dispatched, size, &frame.m_DispatchedCopy);
		}

		Check(render::EndFrame(device, {}, nullptr), "the second frame is submitted");
		Check
		(
			HoldsConstants(frames[0].m_DispatchedCopy, frames[0].m_Constants),
			"the first frame's dispatch read its own pushed constants"
		);

		Check(HoldsConstants(frames[0].m_UploadedCopy, frames[0].m_Constants), "the first frame's upload copied its own bytes");

		Check
		(
			HoldsConstants(frames[1].m_DispatchedCopy, frames[1].m_Constants),
			"the second frame's dispatch read its own pushed constants"
		);

		Check
		(
			HoldsConstants(frames[1].m_UploadedCopy, frames[1].m_Constants),
			"the second frame's upload copied its own bytes"
		);
	}

	// Native Vulkan only: each frame slot has rings and uniform sets of its own. A second device is used, with two slots
	// whatever count the run asked for.
	void CheckFrameSlotsKeepTheirData(const render::gputest::CommonOptions& options)
	{
		render::gputest::CommonOptions slotOptions = options;
		slotOptions.m_FrameSlotCount = SLOT_DATA_FRAME_COUNT;
		render::Device device;

		if (!render::gputest::CreateTestDevice(device, slotOptions))
		{
			Check(false, "device with two frame slots");

			return;
		}

		if (SkipUnlessNativeVulkan(device))
		{
			render::DestroyDevice(device);

			return;
		}

		std::printf("Frame slot data\n");

		if (render::GetFrameSlotCount(device) < SLOT_DATA_FRAME_COUNT)
		{
			std::printf("  not run: %s holds the device at one slot\n", render::FRAME_SLOTS_ENVIRONMENT);
			render::DestroyDevice(device);

			return;
		}

		char shaderDirectory[SHADER_DIRECTORY_CAPACITY];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		std::vector<u8> spirv;
		std::vector<u8> dxil;

		if (!render::ReadShaderBlobForBackend
		(
			shaderDirectory,
			"DeviceLimitsTest",
			"CSCopyConstants",
			render::UsesSPIRVShaders(device),
			spirv,
			dxil
		))
		{
			ReportMissingShaderBlobs();
			render::DestroyDevice(device);

			return;
		}

		const render::ComputePipelineHandle copyPipeline =
			render::CreateComputePipeline(device, MakeCopyPipelineDesc(spirv, dxil));

		Check(!core::IsNullHandle(copyPipeline), "compute pipeline created");
		SlotDataFrame frames[SLOT_DATA_FRAME_COUNT];

		for (u32 frame = 0; frame < SLOT_DATA_FRAME_COUNT; ++frame)
		{
			frames[frame].m_Uploaded = CreateSmallBuffer(device);
			frames[frame].m_Dispatched = render::CreateBuffer
			(
				device,
				{
					.m_DebugName = "LimitsSlotDataBuffer",
					.m_Size = BUFFER_BYTES,
					.m_Usage = render::BUFFER_USAGE_COMPUTE_WRITE,
				}
			);

			for (u32 i = 0; i < COPIED_CONSTANT_COUNT; ++i)
			{
				frames[frame].m_Constants[i] = SLOT_DATA_CONSTANT + frame * SLOT_DATA_STEP + i;
			}
		}

		RunSlotDataFrames(device, copyPipeline, frames);

		for (const SlotDataFrame& frame : frames)
		{
			render::DestroyBuffer(device, frame.m_Dispatched);
			render::DestroyBuffer(device, frame.m_Uploaded);
		}

		render::DestroyComputePipeline(device, copyPipeline);
		Check(render::gputest::HasNoValidationMessages(device), "no validation messages on the two-slot device");

		render::DestroyDevice(device);
	}

	// A pipeline made with a destroyed fragment shader's handle is refused, also when another shader holds the slot by now.
	void CheckStaleFragmentShaderIsRefused(render::Device& device)
	{
		std::printf("Stale fragment shader\n");
		char shaderDirectory[SHADER_DIRECTORY_CAPACITY];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		std::vector<u8> vertexSpirv;
		std::vector<u8> vertexDxil;
		std::vector<u8> fragmentSpirv;
		std::vector<u8> fragmentDxil;
		const bool usesSpirv = render::UsesSPIRVShaders(device);

		if (!render::ReadShaderBlobForBackend(shaderDirectory, "Particles", "VSParticle", usesSpirv, vertexSpirv, vertexDxil) ||
			!render::ReadShaderBlobForBackend
			(
				shaderDirectory,
				"Particles",
				"PSParticle",
				usesSpirv,
				fragmentSpirv,
				fragmentDxil
			))
		{
			ReportMissingShaderBlobs();

			return;
		}

		const render::ShaderHandle vertexShader = render::CreateShader
		(
			device,
			{
				.m_DebugName = "LimitsStaleVertexShader",
				.m_Stage = render::ShaderStage::VERTEX,
				.m_EntryPoint = "VSParticle",
				.m_Spirv = vertexSpirv.data(),
				.m_SpirvSize = static_cast<u32>(vertexSpirv.size()),
				.m_Dxil = vertexDxil.data(),
				.m_DxilSize = static_cast<u32>(vertexDxil.size()),
				.m_StorageBufferCount = PARTICLE_VERTEX_BUFFER_COUNT,
				.m_UniformBufferCount = 1,
			}
		);

		const render::ShaderDesc fragmentDesc =
		{
			.m_DebugName = "LimitsStaleFragmentShader",
			.m_Stage = render::ShaderStage::FRAGMENT,
			.m_EntryPoint = "PSParticle",
			.m_Spirv = fragmentSpirv.data(),
			.m_SpirvSize = static_cast<u32>(fragmentSpirv.size()),
			.m_Dxil = fragmentDxil.data(),
			.m_DxilSize = static_cast<u32>(fragmentDxil.size()),
		};

		const render::ShaderHandle destroyed = render::CreateShader(device, fragmentDesc);
		render::DestroyShader(device, destroyed);
		const render::ShaderHandle successor = render::CreateShader(device, fragmentDesc);
		Check(successor.m_Index == destroyed.m_Index, "the new fragment shader takes the destroyed one's slot");

		render::GraphicsPipelineDesc desc;
		desc.m_DebugName = "LimitsStalePipeline";
		desc.m_VertexShader = vertexShader;
		desc.m_FragmentShader = destroyed;
		desc.m_DepthFormat = render::TextureFormat::NONE;
		desc.m_IsDepthTestEnabled = false;
		desc.m_IsDepthWriteEnabled = false;
		const render::GraphicsPipelineHandle pipeline = render::CreateGraphicsPipeline(device, desc);
		Check(core::IsNullHandle(pipeline), "a pipeline with a destroyed fragment shader is refused");

		render::DestroyGraphicsPipeline(device, pipeline);
		render::DestroyShader(device, successor);
		render::DestroyShader(device, vertexShader);
	}

	// A pass with more colour attachments than the limit is refused before any backend reads the array.
	void CheckTooManyColourAttachmentsAreRefused(render::Device& device)
	{
		std::printf("Colour attachment count\n");
		render::TextureHandle targets[render::MAX_COLOR_ATTACHMENTS] = {};
		render::RenderPassDesc passDesc;
		passDesc.m_DebugName = "LimitsTooManyTargets";

		for (u32 i = 0; i < render::MAX_COLOR_ATTACHMENTS; ++i)
		{
			targets[i] = CreateSmallTexture(device);
			passDesc.m_Colors[i] = { .m_Texture = targets[i] };
		}

		passDesc.m_ColorCount = render::MAX_COLOR_ATTACHMENTS + 1;

		if (render::BeginFrame(device))
		{
			const bool isBegun = render::BeginRenderPass(device, passDesc);
			Check(!isBegun, "one colour attachment past the limit is refused");

			if (isBegun)
			{
				render::EndRenderPass(device);
			}

			Check(render::EndFrame(device, {}, nullptr), "frame submitted");
		}
		else
		{
			Check(false, "BeginFrame");
		}

		for (const render::TextureHandle target : targets)
		{
			render::DestroyTexture(device, target);
		}
	}

	// Native Vulkan only: a pass refused for a later attachment leaves the layouts of the earlier ones alone.
	void CheckRefusedPassMovesNoAttachment(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Refused render pass\n");
		const render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const render::TextureHandle valid = CreateSmallTexture(device);
		const render::TextureHandle destroyed = CreateSmallTexture(device);
		render::DestroyTexture(device, destroyed);
		render::RenderPassDesc passDesc;
		passDesc.m_DebugName = "LimitsRefusedPass";
		passDesc.m_ColorCount = 2;
		passDesc.m_Colors[0] = { .m_Texture = valid };
		passDesc.m_Colors[1] = { .m_Texture = destroyed };

		if (render::BeginFrame(device))
		{
			const VkImageLayout layoutBefore = vk.m_Textures[valid.m_Index].m_Layout;
			Check(!render::BeginRenderPass(device, passDesc), "a pass with a destroyed attachment is refused");

			Check(vk.m_Textures[valid.m_Index].m_Layout == layoutBefore, "the valid attachment keeps its layout");

			Check(render::EndFrame(device, {}, nullptr), "frame submitted");
		}
		else
		{
			Check(false, "BeginFrame");
		}

		render::DestroyTexture(device, valid);
	}

	// Native Vulkan only: a compute pass refused for a later read-write texture leaves the layout of the earlier ones alone.
	void CheckRefusedComputePassMovesNoTexture(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Refused compute pass\n");
		const render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const render::TextureDesc desc =
		{
			.m_DebugName = "LimitsRefusedComputeTexture",
			.m_Width = TEXTURE_SIZE,
			.m_Height = TEXTURE_SIZE,
			.m_Format = render::TextureFormat::R32F,
			.m_IsComputeWritable = true,
		};

		const render::TextureHandle valid = render::CreateTexture(device, desc);
		const render::TextureHandle destroyed = render::CreateTexture(device, desc);
		render::DestroyTexture(device, destroyed);
		const render::TextureHandle textures[2] = { valid, destroyed };

		if (render::BeginFrame(device))
		{
			const VkImageLayout layoutBefore = vk.m_Textures[valid.m_Index].m_Layout;
			Check(!render::BeginComputePass(device, textures, 2, nullptr, 0), "a pass with a destroyed texture is refused");

			Check(vk.m_Textures[valid.m_Index].m_Layout == layoutBefore, "the valid texture keeps its layout");

			Check(render::EndFrame(device, {}, nullptr), "frame submitted");
		}
		else
		{
			Check(false, "BeginFrame");
		}

		render::DestroyTexture(device, valid);
	}

	void CheckNonCoherentMappedCopies(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		u32 memoryTypeBits = 0;

		for (u32 type = 0; type < vk.m_MemoryProperties.memoryTypeCount; ++type)
		{
			const VkMemoryPropertyFlags flags = vk.m_MemoryProperties.memoryTypes[type].propertyFlags;

			if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0 && (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0)
			{
				memoryTypeBits |= 1u << type;
			}
		}

		if (memoryTypeBits == 0)
		{
			std::printf("  skipped: device has no host-visible non-coherent memory type\n");
			g_HasSkippedSection = true;

			return;
		}

		VmaAllocation sourceAllocation = nullptr;
		VmaAllocation destinationAllocation = nullptr;
		void* sourceMemory = nullptr;
		void* destinationMemory = nullptr;
		const VkBuffer source = render::vulkan::CreateMappedBuffer
		(
			vk,
			BUFFER_BYTES,
			VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
			&sourceAllocation,
			&sourceMemory,
			"NonCoherentSource",
			false,
			memoryTypeBits
		);

		const VkBuffer destination = render::vulkan::CreateMappedBuffer
		(
			vk,
			BUFFER_BYTES,
			VK_BUFFER_USAGE_TRANSFER_DST_BIT,
			&destinationAllocation,
			&destinationMemory,
			"NonCoherentDestination",
			true,
			memoryTypeBits
		);

		if (source == VK_NULL_HANDLE || destination == VK_NULL_HANDLE)
		{
			Check(false, "non-coherent buffers allocated");
			render::vulkan::DestroyMappedBuffer(vk, source, sourceAllocation);
			render::vulkan::DestroyMappedBuffer(vk, destination, destinationAllocation);

			return;
		}

		// Buffer-copy alignment is smaller than a typical non-coherent atom; VMA must expand the flush range safely.
		constexpr u32 COPY_OFFSET = sizeof(u32);
		constexpr u32 COPY_BYTES = BUFFER_BYTES - COPY_OFFSET * 2;
		std::memset(sourceMemory, FILLING_UNIFORM_BYTE, BUFFER_BYTES);
		render::vulkan::FlushMapped(vk, sourceAllocation, COPY_OFFSET, COPY_BYTES);
		const bool isFrameOpen = render::BeginFrame(device);
		Check(isFrameOpen, "non-coherent copy frame begins");

		if (isFrameOpen)
		{
			const VkBufferCopy copy =
			{
				.srcOffset = COPY_OFFSET,
				.dstOffset = COPY_OFFSET,
				.size = COPY_BYTES,
			};

			vkCmdCopyBuffer(vk.m_CommandBuffer, source, destination, 1, &copy);
			const VkMemoryBarrier2 barrier =
			{
				.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
				.pNext = nullptr,
				.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
				.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
				.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
				.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
			};

			const VkDependencyInfo dependency =
			{
				.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
				.pNext = nullptr,
				.dependencyFlags = 0,
				.memoryBarrierCount = 1,
				.pMemoryBarriers = &barrier,
				.bufferMemoryBarrierCount = 0,
				.pBufferMemoryBarriers = nullptr,
				.imageMemoryBarrierCount = 0,
				.pImageMemoryBarriers = nullptr,
			};

			vkCmdPipelineBarrier2(vk.m_CommandBuffer, &dependency);
			const bool isDone = render::EndFrame(device, {}, nullptr);
			Check(isDone, "non-coherent copy submitted and waited");

			if (isDone)
			{
				render::vulkan::InvalidateMapped(vk, destinationAllocation);
				Check
				(
					std::memcmp
					(
						static_cast<u8*>(sourceMemory) + COPY_OFFSET,
						static_cast<u8*>(destinationMemory) + COPY_OFFSET,
						COPY_BYTES
					) == 0,
					"flush and invalidate expose the copied non-coherent bytes"
				);
			}
		}

		if (vk.m_IsDeviceLost)
		{
			// A failed wait may leave either buffer in use; device teardown drains these deferred objects.
			render::vulkan::QueueDeferredDestroy(vk, { .m_Buffer = source, .m_Allocation = sourceAllocation });
			render::vulkan::QueueDeferredDestroy(vk, { .m_Buffer = destination, .m_Allocation = destinationAllocation });

			return;
		}

		render::vulkan::DestroyMappedBuffer(vk, source, sourceAllocation);
		render::vulkan::DestroyMappedBuffer(vk, destination, destinationAllocation);
	}

	void CheckFailedFrameDataAllocationKeepsTheRing(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

		if (!render::BeginFrame(device))
		{
			Check(false, "frame-data allocation failure frame begins");

			return;
		}

		const render::vulkan::FrameDataRing& ring = render::vulkan::GetCurrentFrameDataRing(vk);
		const VkBuffer buffer = ring.m_Buffer;
		const u32 capacity = ring.m_Capacity;
		const u32 offset = vk.m_FrameDataOffset;
		const u32 rollovers = vk.m_FrameDataRolloverCount;
		vk.m_Faults.m_ShouldFailMappedBufferAllocation = true;
		Check(!render::vulkan::RollOverFrameDataRing(vk), "injected ring allocation failure is returned");
		Check(!vk.m_Faults.m_ShouldFailMappedBufferAllocation, "ring replacement consumed the allocation failure");
		Check(ring.m_Buffer == buffer && ring.m_Capacity == capacity, "failed allocation preserves the live ring");
		Check
		(
			vk.m_FrameDataOffset == offset && vk.m_FrameDataRolloverCount == rollovers,
			"failed allocation preserves counters"
		);

		Check(render::EndFrame(device, {}, nullptr), "a refused explicit replacement leaves the frame usable");
	}

	void CheckRecordedReadbackFailures(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const render::TextureHandle texture = CreateSmallTexture(device);
		std::vector<u8> pixels(TEXTURE_SIZE * TEXTURE_SIZE * 4, FILLING_UNIFORM_BYTE);

		if (core::IsNullHandle(texture))
		{
			Check(false, "recorded readback texture created");

			return;
		}

		constexpr u32 ALLOCATION_FAILURE = 0;
		constexpr u32 RECYCLE_THEN_SUBMIT_FAILURE = 2;
		constexpr u32 COMPUTE_SUBMIT_FAILURE = 3;
		const bool hasAsyncCompute = render::HasTier(device.m_Capabilities, render::DEVICE_TIER_ASYNC_COMPUTE);
		const u32 failureCaseCount = COMPUTE_SUBMIT_FAILURE + (hasAsyncCompute ? 1u : 0u);

		for (u32 failure = 0; failure < failureCaseCount; ++failure)
		{
			if (!render::BeginFrame(device))
			{
				Check(false, "recorded readback failure frame begins");
				break;
			}

			if (failure == ALLOCATION_FAILURE)
			{
				vk.m_Faults.m_ShouldFailMappedBufferAllocation = true;
				Check
				(
					render::RecordTextureReadback(device, texture) == render::INVALID_TEXTURE_READBACK,
					"failed immediate staging allocation is returned"
				);

				Check(device.m_TextureReadbacks.empty(), "failed immediate copy leaves no owned staging buffer");
				Check(render::EndFrame(device, {}, nullptr), "refused immediate copy leaves recording usable");
				continue;
			}

			Check(render::UploadToTexture(device, texture, pixels.data(), TEXTURE_SIZE, TEXTURE_SIZE), "texture upload queued");
			const u32 request = render::RecordTextureReadback(device, texture);
			Check(request != render::INVALID_TEXTURE_READBACK, "immediate copy recorded");
			Check(render::SetTextureReadbackDestination(device, request, pixels), "immediate copy destination attached");

			if (failure == RECYCLE_THEN_SUBMIT_FAILURE)
			{
				Check(render::vulkan::RecycleVulkanUploadRing(device), "copy submitted before the final submission fails");
			}

			if (failure == COMPUTE_SUBMIT_FAILURE)
			{
				render::BeginAsyncCompute(device);
				vk.m_Faults.m_ShouldFailComputeSubmit = true;
				render::EndAsyncCompute(device);
				Check(vk.m_CommandBuffer == VK_NULL_HANDLE, "failed queue switch drops the remaining recording");
			}
			else
			{
				vk.m_Faults.m_ShouldFailGraphicsSubmit = true;
			}

			Check(!render::EndFrame(device, {}, nullptr), "failed final submission rejects recorded readback");
			Check(pixels.empty(), "a failed frame delivers no stale captured pixels");
			Check(device.m_TextureReadbacks.empty(), "failed frame releases recorded readback ownership");
			pixels.assign(TEXTURE_SIZE * TEXTURE_SIZE * 4, FILLING_UNIFORM_BYTE);
		}

		Check(render::BeginFrame(device) && render::EndFrame(device, {}, nullptr), "the next readback frame is usable");
		render::DestroyTexture(device, texture);
	}

	void CheckSamplingExportIsChecked(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const render::TextureHandle texture = CreateSmallTexture(device);
		VkImageView view = VK_NULL_HANDLE;

		if (core::IsNullHandle(texture))
		{
			Check(false, "sampling export texture created");

			return;
		}

		vk.m_Faults.m_ShouldFailGraphicsSubmit = true;
		Check(!render::PrepareVulkanTextureForSampling(device, texture, view), "failed export transition is refused");
		Check(view == VK_NULL_HANDLE, "failed export clears the view");
		Check(vk.m_Textures[texture.m_Index].m_Layout == VK_IMAGE_LAYOUT_UNDEFINED, "failed export restores its old layout");
		Check(!render::PrepareVulkanTextureForSampling(device, texture, view), "a lost frame cannot export its texture");
		Check(render::BeginFrame(device) && render::EndFrame(device, {}, nullptr), "a new frame recovers after failed export");
		Check(render::PrepareVulkanTextureForSampling(device, texture, view), "an undefined texture is prepared for sampling");
		Check(view != VK_NULL_HANDLE, "prepared export has a view");
		Check
		(
			render::GetVulkanTextureLayout(device, texture) == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			"prepared export completed its shader-read transition"
		);

		const u64 frameNumber = device.m_FrameNumber;
		Check(render::PrepareVulkanTextureForSampling(device, texture, view), "already readable texture exports again");
		Check(device.m_FrameNumber == frameNumber, "already readable export submits no frame");

		if (render::BeginFrame(device))
		{
			Check(!render::PrepareVulkanTextureForSampling(device, texture, view), "export during recording is refused");
			Check(view == VK_NULL_HANDLE, "refused export clears a previously exported view");
			Check(render::EndFrame(device, {}, nullptr), "recording survives refused export");
		}

		vk.m_Textures[texture.m_Index].m_IsAliased = true;
		Check(!render::PrepareVulkanTextureForSampling(device, texture, view), "aliased storage cannot escape its lifetime");
		vk.m_Textures[texture.m_Index].m_IsAliased = false;
		render::DestroyTexture(device, texture);
		Check(!render::PrepareVulkanTextureForSampling(device, texture, view), "destroyed texture export is refused");
		const render::TextureHandle unsampled = render::CreateTexture
		(
			device,
			{
				.m_DebugName = "UnsampledExport",
				.m_Width = TEXTURE_SIZE,
				.m_Height = TEXTURE_SIZE,
				.m_Format = render::TextureFormat::RGBA32F,
			}
		);

		Check(!core::IsNullHandle(unsampled), "unsampled target created");
		Check(!render::PrepareVulkanTextureForSampling(device, unsampled, view), "image without sampled usage cannot export");
		Check(view == VK_NULL_HANDLE, "unsampled export has no view");
		render::DestroyTexture(device, unsampled);
	}

	// Native Vulkan only: a readback whose staging memory cannot be allocated fails the frame and leaves no old bytes.
	void CheckFailedReadbackAllocationFailsTheFrame(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Failed readback allocation\n");
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const render::BufferHandle buffer = CreateSmallBuffer(device);
		std::vector<u8> copied(BUFFER_BYTES, FILLING_UNIFORM_BYTE);

		if (render::BeginFrame(device))
		{
			render::QueueBufferReadback(device, buffer, BUFFER_BYTES, &copied);
			vk.m_Faults.m_ShouldFailMappedBufferAllocation = true;
			Check(!render::EndFrame(device, {}, nullptr), "a frame that drops a readback returns false");
			Check(copied.empty(), "the dropped readback's destination is empty");
		}
		else
		{
			Check(false, "BeginFrame");
		}

		if (render::BeginFrame(device))
		{
			render::QueueBufferReadback(device, buffer, BUFFER_BYTES, &copied);
			Check(render::EndFrame(device, {}, nullptr), "the next frame returns true");
			Check(copied.size() == BUFFER_BYTES, "the next readback is delivered");
		}
		else
		{
			Check(false, "the next BeginFrame");
		}

		render::DestroyBuffer(device, buffer);
	}

	// Native Vulkan only: the frame's barrier count covers the barriers it recorded (a readback frame records full barriers) and
	// starts over with the next frame.
	void CheckBarriersAreCountedPerFrame(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Barrier count\n");
		const render::BufferHandle buffer = CreateSmallBuffer(device);
		std::vector<u8> copied;
		u32 recordedBarriers = 0;

		if (render::BeginFrame(device))
		{
			render::QueueBufferReadback(device, buffer, BUFFER_BYTES, &copied);
			Check(render::EndFrame(device, {}, nullptr), "the frame with a readback is submitted");
			recordedBarriers = device.m_BarriersThisFrame;
			Check(recordedBarriers >= READBACK_FRAME_FULL_BARRIERS, "the readback frame's barriers are counted");
		}
		else
		{
			Check(false, "BeginFrame");
		}

		// The next frame records nothing yet: a counter that was not reset still holds the previous frame's barriers.
		if (render::BeginFrame(device))
		{
			Check(device.m_BarriersThisFrame <= MAX_FRAME_START_BARRIERS, "the counter starts the next frame over");
			Check(device.m_BarriersThisFrame < recordedBarriers, "the next frame does not keep the previous count");
			Check(render::EndFrame(device, {}, nullptr), "the next frame is submitted");
		}
		else
		{
			Check(false, "the next BeginFrame");
		}

		render::DestroyBuffer(device, buffer);
	}

	// Native Vulkan only: layouts recorded into a command buffer that is never submitted are taken back.
	void CheckFailedGraphicsSubmitRestoresLayouts(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Failed graphics submit\n");
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const render::TextureHandle texture = CreateSmallTexture(device);
		const std::vector<u8> pixels(TEXTURE_SIZE * TEXTURE_SIZE * 4, FILLING_UNIFORM_BYTE);

		if (render::BeginFrame(device))
		{
			Check(render::UploadToTexture(device, texture, pixels.data(), TEXTURE_SIZE, TEXTURE_SIZE), "upload queued");

			vk.m_Faults.m_ShouldFailGraphicsSubmit = true;
			Check(!render::EndFrame(device, {}, nullptr), "a frame that is not submitted returns false");
			Check
			(
				vk.m_Textures[texture.m_Index].m_Layout == VK_IMAGE_LAYOUT_UNDEFINED,
				"the texture is back in the layout the GPU left it in"
			);

			Check
			(
				std::count(vk.m_PendingLayoutTextureSlots.begin(), vk.m_PendingLayoutTextureSlots.end(), texture.m_Index) == 1,
				"its first layout is owed again"
			);
		}
		else
		{
			Check(false, "BeginFrame");
		}

		Check(render::BeginFrame(device) && render::EndFrame(device, {}, nullptr), "the next frame returns true");
		render::DestroyTexture(device, texture);
	}

	// Native Vulkan only: a material program keeps its white texture only when the pixel reached the GPU, and the next
	// submit makes it again. The compiles themselves fail (there is no compiler behind the service), which is not looked at.
	void CheckFailedWhiteTextureIsDropped(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Failed white texture upload\n");
		const std::filesystem::path folder = std::filesystem::temp_directory_path() /
			("prismlab_device_limits_shaders_" +
				std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

		material::ShaderService* service = material::ShaderServiceCreate
		(
			{
				.m_CacheDirectory = folder.string(),
				.m_DXCPath = "prismlab_no_such_dxc",
				.m_UseInProcessCompiler = false,
			},
			nullptr
		);

		render::MaterialProgram program;
		device.m_Vulkan->m_Faults.m_ShouldFailGraphicsSubmit = true;
		render::SubmitMaterialHLSL(program, device, *service, 1, "", {}, {}, render::AlphaMode::OPAQUE_SURFACE, false);
		Check(core::IsNullHandle(program.m_WhiteTexture), "a white texture without its pixel is dropped");

		render::SubmitMaterialHLSL(program, device, *service, 1, "", {}, {}, render::AlphaMode::OPAQUE_SURFACE, false);
		Check(!core::IsNullHandle(program.m_WhiteTexture), "the next submit makes it again");

		// a submit made while the caller's frame was open leaves none; the poll that follows makes it, with no submit
		render::DestroyTexture(device, program.m_WhiteTexture);
		program.m_WhiteTexture = {};
		render::PollMaterial(program);
		Check(!core::IsNullHandle(program.m_WhiteTexture), "the next poll makes it again");
		render::DestroyMaterial(program);
		material::ShaderServiceDestroy(service);
		std::error_code ignored;
		std::filesystem::remove_all(folder, ignored);
	}

	// Native Vulkan: a pass with more colour attachments than MAX_COLOR_ATTACHMENTS is refused, not read past the array.
	void CheckRenderPassWithTooManyColorAttachmentsIsRefused(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Too many colour attachments\n");
		const render::TextureHandle target = CreateSmallTexture(device);
		render::RenderPassDesc passDesc;
		passDesc.m_DebugName = "LimitsTooManyColors";
		passDesc.m_ColorCount = render::MAX_COLOR_ATTACHMENTS + 1;

		for (u32 c = 0; c < render::MAX_COLOR_ATTACHMENTS; ++c)
		{
			passDesc.m_Colors[c] = { .m_Texture = target };
		}

		if (render::BeginFrame(device))
		{
			Check(!render::BeginRenderPass(device, passDesc), "a pass with too many colour attachments is refused");
			render::EndFrame(device, {}, nullptr);
		}
		else
		{
			Check(false, "BeginFrame");
		}

		render::DestroyTexture(device, target);
	}

	// Native Vulkan with an async-compute queue: a section that is not submitted drops the rest of the frame.
	void CheckFailedAsyncComputeSubmitFailsTheFrame(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Failed async-compute submit\n");

		if (SkipUnlessTier(device, render::DEVICE_TIER_ASYNC_COMPUTE))
		{
			return;
		}

		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const render::BufferHandle buffer = CreateSmallBuffer(device);
		std::vector<u8> copied(BUFFER_BYTES, FILLING_UNIFORM_BYTE);

		if (render::BeginFrame(device))
		{
			render::BeginAsyncCompute(device);
			vk.m_Faults.m_ShouldFailComputeSubmit = true;
			render::EndAsyncCompute(device);
			Check(vk.m_CommandBuffer == VK_NULL_HANDLE, "the frame's later work is not recorded");
			render::QueueBufferReadback(device, buffer, BUFFER_BYTES, &copied);
			Check(!render::EndFrame(device, {}, nullptr), "a frame without its compute work returns false");
			Check(copied.empty(), "it delivers no readback");
		}
		else
		{
			Check(false, "BeginFrame");
		}

		Check(render::BeginFrame(device) && render::EndFrame(device, {}, nullptr), "the next frame returns true");

		// A refused graphics submit keeps the wait on the compute result for the submit that follows it.
		constexpr u64 PENDING_COMPUTE_WAIT = 1;

		if (render::BeginFrame(device))
		{
			vk.m_ComputeWaitValue = PENDING_COMPUTE_WAIT;
			vk.m_Faults.m_ShouldFailGraphicsSubmit = true;
			Check(!render::EndFrame(device, {}, nullptr), "the injected graphics submit failure is reported");
			Check(vk.m_ComputeWaitValue == PENDING_COMPUTE_WAIT, "a refused submit keeps the compute wait");
		}
		else
		{
			Check(false, "BeginFrame");
		}

		Check(render::BeginFrame(device) && render::EndFrame(device, {}, nullptr), "the frame after it returns true");
		render::DestroyBuffer(device, buffer);
	}

	// Native Vulkan with an async-compute queue: only compute-writable textures are shared with that queue.
	void CheckSampledTextureStaysOffTheComputeQueue(render::Device& device)
	{
		if (SkipUnlessNativeVulkan(device))
		{
			return;
		}

		std::printf("Async-compute textures\n");

		if (SkipUnlessTier(device, render::DEVICE_TIER_ASYNC_COMPUTE))
		{
			return;
		}

		const render::vulkan::StageBindings& bindings = device.m_Vulkan->m_Stages[render::vulkan::STAGE_COMPUTE];
		const render::TextureHandle sampled = CreateSmallTexture(device);
		const render::TextureHandle storage = render::CreateTexture
		(
			device,
			{
				.m_DebugName = "LimitsAsyncStorageTexture",
				.m_Width = TEXTURE_SIZE,
				.m_Height = TEXTURE_SIZE,
				.m_Format = render::TextureFormat::R32F,
				.m_IsComputeWritable = true,
			}
		);

		if (render::BeginFrame(device))
		{
			render::BeginAsyncCompute(device);
			render::BindComputeTextures(device, 0, &storage, 1);
			Check(bindings.m_Textures[0] == storage, "a compute-writable texture is bound");
			render::BindComputeTextures(device, 0, &sampled, 1);
			Check(core::IsNullHandle(bindings.m_Textures[0]), "a sampled-only texture leaves the slot empty");

			render::EndAsyncCompute(device);
			render::BindComputeTextures(device, 0, &sampled, 1);
			Check(bindings.m_Textures[0] == sampled, "the graphics queue binds it");
			Check(render::EndFrame(device, {}, nullptr), "frame submitted");
		}
		else
		{
			Check(false, "BeginFrame");
		}

		render::DestroyTexture(device, sampled);
		render::DestroyTexture(device, storage);
	}

	// Native Vulkan only: a descriptor-set layout that cannot be made fails its pipeline and is not remembered. A second
	// device is used, so that the layout is not in the cache already.
	void CheckFailedSetLayoutIsNotCached(const render::gputest::CommonOptions& options)
	{
		render::Device device;

		if (!render::gputest::CreateTestDevice(device, options))
		{
			Check(false, "second device");

			return;
		}

		if (SkipUnlessNativeVulkan(device))
		{
			render::DestroyDevice(device);

			return;
		}

		std::printf("Failed descriptor-set layout\n");
		char shaderDirectory[SHADER_DIRECTORY_CAPACITY];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		std::vector<u8> spirv;
		std::vector<u8> dxil;

		if (!render::ReadShaderBlobForBackend(shaderDirectory, "Particles", "CSReset", true, spirv, dxil))
		{
			ReportMissingShaderBlobs();
			render::DestroyDevice(device);

			return;
		}

		const render::ComputePipelineDesc desc = MakeResetPipelineDesc(spirv, dxil);
		device.m_Vulkan->m_Faults.m_ShouldFailSetLayout = true;
		const render::ComputePipelineHandle failed = render::CreateComputePipeline(device, desc);
		Check(core::IsNullHandle(failed), "a pipeline without its set layout is refused");
		const render::ComputePipelineHandle retried = render::CreateComputePipeline(device, desc);
		Check(!core::IsNullHandle(retried), "the next pipeline with the same layout is made");
		render::DestroyComputePipeline(device, failed);
		render::DestroyComputePipeline(device, retried);
		Check(render::gputest::HasNoValidationMessages(device), "no validation messages on the second device");

		render::DestroyDevice(device);
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	render::gputest::CommonOptions options;

	for (int i = 1; i < argc; ++i)
	{
		render::gputest::ParseCommonOption(argc, argv, i, options);
	}

	render::Device device;

	if (!render::gputest::CreateTestDevice(device, options))
	{
		return EXIT_SKIPPED;
	}

	std::printf("Device limits on %s\n", render::GetBackendName(device));
	CheckCaps(device);
	CheckTooManyParticlesAreRefused(device);
	CheckFailedParticleStepIsNotDrawn(device);
	CheckBindlessSlotsWaitForTheFrame(device);
	CheckUnchangedBindsStayClean(device);
	CheckDestroyedReadWriteResourcesLeaveTheSets(device);
	CheckBoundPipelinesAreKept(device);
	CheckBrokenBindsSkipDraws(device);
	CheckDescriptorSetCacheStaysBounded(device);
	CheckFrameDataRingGrows(device);
	CheckFrameSlotsKeepTheirData(options);
	CheckStaleFragmentShaderIsRefused(device);
	CheckTooManyColourAttachmentsAreRefused(device);
	CheckRefusedPassMovesNoAttachment(device);
	CheckRefusedComputePassMovesNoTexture(device);
	CheckFailedReadbackAllocationFailsTheFrame(device);
	CheckFailedFrameDataAllocationKeepsTheRing(device);
	CheckNonCoherentMappedCopies(device);
	CheckRecordedReadbackFailures(device);
	CheckSamplingExportIsChecked(device);
	CheckBarriersAreCountedPerFrame(device);
	CheckFailedGraphicsSubmitRestoresLayouts(device);
	CheckFailedWhiteTextureIsDropped(device);
	CheckRenderPassWithTooManyColorAttachmentsIsRefused(device);
	CheckFailedAsyncComputeSubmitFailsTheFrame(device);
	CheckSampledTextureStaysOffTheComputeQueue(device);
	CheckFailedSetLayoutIsNotCached(options);
	const u32 validationMessages = render::GetValidationMessageCount(device);
	std::printf("  validation messages: %u\n", validationMessages);
	Check(render::gputest::HasNoValidationMessages(device), "no validation messages");
	render::DestroyDevice(device);

	if (g_NativeVulkanOnlySectionCount > 0)
	{
		std::printf("%u sections are native Vulkan only and did not apply to this backend\n", g_NativeVulkanOnlySectionCount);
	}

	const int exitCode = render::gputest::FinishTest(g_FailureCount);

	if (exitCode == 0 && g_HasSkippedSection)
	{
		std::printf("SKIP: at least one section did not run\n");

		return EXIT_SKIPPED;
	}

	return exitCode;
}
