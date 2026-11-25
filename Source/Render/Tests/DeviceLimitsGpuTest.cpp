// Source/Render/Tests/DeviceLimitsGpuTest.cpp
// Resource caps and lifetimes on a real device, per backend:
//   - caps: 200 sampled textures and 200 storage buffers live at once (the caps were 64 each, below one glTF scene's images);
//   - bindless slots: textures destroyed inside a frame give their heap slots back only after the frame's wait, so the
//     textures created right after them in the same frame get other slots (native Vulkan; the validation layer, when
//     installed, checks the descriptors);
//   - unchanged binds: binding the texture and storage buffer already bound leaves the stage's descriptor sets clean,
//     binding another resource or destroying a bound one marks them dirty, the read-write resources of a compute pass
//     included (native Vulkan, no draw or dispatch);
//   - bound pipelines: binding the graphics or compute pipeline already bound leaves the sets clean; a pipeline
//     created in a destroyed one's slot and the first bind of a new pass are recorded (native Vulkan, no draw or
//     dispatch; skipped when the shader blobs are not built);
//   - the validation layer reported nothing (GetValidationMessageCount; the layer loads with PRISMLAB_VULKAN_VALIDATION=1).
//   prismlab_render_device_limits_gpu_tests [--backend direct3d12|sdlgpu-vulkan|vulkan]     exit 0 = pass, 1 = fail, 77 = skipped
#include <cstdio>
#include <cstring>
#include <vector>

#include "GpuTestSupport.h"

#include "Render/Device.h"
#include "Render/Renderer.h" // DefaultShaderDirectory
#include "Render/ShaderBlobs.h"
#include "Render/Vulkan/VulkanDevice.h"

using namespace render;

namespace
{
	constexpr int EXIT_SKIPPED = render::gputest::EXIT_SKIPPED; // CTest SKIP_RETURN_CODE (GpuTestSupport.h)
	constexpr u32 RESOURCE_COUNT = 200; // above the old caps of 64, well below the new ones
	constexpr u32 TEXTURE_SIZE = 4;
	constexpr u32 BUFFER_BYTES = 256;
	constexpr u32 REUSE_COUNT = 8; // textures destroyed and created again inside one frame
	constexpr u32 SHADER_DIRECTORY_CAPACITY = 512; // characters of the compiled shaders' folder path
	// Resource counts of the Particles.hlsl entry points the pipeline checks build from.
	constexpr u32 PARTICLE_READ_WRITE_BUFFER_COUNT = 4; // CSReset's set: particles, live list, counter, draw arguments
	constexpr u32 PARTICLE_VERTEX_BUFFER_COUNT = 2; // VSParticle: particles, live list
	u32 g_FailureCount = 0;

	void Check(bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		g_FailureCount += ok ? 0u : 1u;
	}

	BufferHandle CreateSmallBuffer(Device& device)
	{
		return CreateBuffer
		(
			device,
			{
				.m_DebugName = "LimitsBuffer",
				.m_Size = BUFFER_BYTES,
				.m_Usage = BUFFER_USAGE_STORAGE_READ,
			}
		);
	}

	TextureHandle CreateSmallTexture(Device& device)
	{
		return CreateTexture
		(
			device,
			{ .m_DebugName = "LimitsTexture",
			  .m_Width = TEXTURE_SIZE,
			  .m_Height = TEXTURE_SIZE,
			  .m_Format = TextureFormat::RGBA8 }
		);
	}

	void CheckCaps(Device& device)
	{
		std::printf("Caps\n");
		std::vector<TextureHandle> textures;
		std::vector<BufferHandle> buffers;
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
		for (const TextureHandle texture : textures)
		{
			DestroyTexture(device, texture);
		}
		for (const BufferHandle buffer : buffers)
		{
			DestroyBuffer(device, buffer);
		}
	}

	// Native Vulkan only: inside a frame, a destroyed texture's heap slot is not handed to a texture created later in the frame.
	void CheckBindlessSlotsWaitForTheFrame(Device& device)
	{
		if (device.m_Backend != DeviceBackend::VULKAN)
		{
			return;
		}
		std::printf("Bindless slots\n");
		const vulkan::VulkanDevice& vk = *device.m_Vulkan;
		TextureHandle old[REUSE_COUNT] = {};
		std::vector<u32> oldSlots;
		for (TextureHandle& texture : old)
		{
			texture = CreateSmallTexture(device);
			oldSlots.push_back(vk.m_Textures[texture.m_Index].m_BindlessIndex);
		}
		bool isReused = false;
		TextureHandle fresh[REUSE_COUNT] = {};
		if (BeginFrame(device))
		{
			for (const TextureHandle texture : old)
			{
				DestroyTexture(device, texture);
			}
			for (TextureHandle& texture : fresh)
			{
				texture = CreateSmallTexture(device);
				const u32 slot = vk.m_Textures[texture.m_Index].m_BindlessIndex;
				for (const u32 oldSlot : oldSlots)
				{
					isReused = isReused || (slot != INVALID_BINDLESS_INDEX && slot == oldSlot);
				}
			}
			Check(EndFrame(device, {}, nullptr), "frame submitted");
		}
		else
		{
			Check(false, "BeginFrame");
		}
		Check(!isReused, "no heap slot is reused inside the frame that freed it");
		for (const TextureHandle texture : fresh)
		{
			DestroyTexture(device, texture);
		}
	}

	// Native Vulkan only: binding what is already bound must not mark the descriptor sets for a rebind; a change must.
	// The flag is cleared by hand where a draw would clear it.
	void CheckUnchangedBindsStayClean(Device& device)
	{
		if (device.m_Backend != DeviceBackend::VULKAN)
		{
			return;
		}
		std::printf("Unchanged binds\n");
		vulkan::StageBindings& bindings = device.m_Vulkan->m_Stages[vulkan::STAGE_FRAGMENT];
		const TextureHandle textures[2] = { CreateSmallTexture(device), CreateSmallTexture(device) };
		const BufferHandle buffers[2] = { CreateSmallBuffer(device), CreateSmallBuffer(device) };
		BindFragmentTextures(device, 0, &textures[0], 1);
		BindFragmentStorageBuffers(device, 0, &buffers[0], 1);
		bindings.m_AreResourcesDirty = false;
		BindFragmentTextures(device, 0, &textures[0], 1);
		BindFragmentStorageBuffers(device, 0, &buffers[0], 1);
		Check(!bindings.m_AreResourcesDirty, "the same texture and buffer keep the sets");
		BindFragmentTextures(device, 0, &textures[1], 1);
		Check(bindings.m_AreResourcesDirty, "another texture marks the sets dirty");
		bindings.m_AreResourcesDirty = false;
		BindFragmentStorageBuffers(device, 0, &buffers[1], 1);
		Check(bindings.m_AreResourcesDirty, "another buffer marks the sets dirty");
		// An empty handle compares equal to the slot the destroy emptied, so only the destroy itself can mark the sets.
		const TextureHandle noTexture{};
		bindings.m_AreResourcesDirty = false;
		DestroyTexture(device, textures[1]);
		BindFragmentTextures(device, 0, &noTexture, 1);
		Check(bindings.m_AreResourcesDirty, "destroying a bound texture marks the sets dirty");
		bindings.m_AreResourcesDirty = false;
		BindFragmentTextures(device, 0, &textures[1], 1);
		Check(bindings.m_AreResourcesDirty, "a destroyed texture bound again marks the sets dirty");
		const BufferHandle noBuffer{};
		bindings.m_AreResourcesDirty = false;
		DestroyBuffer(device, buffers[1]);
		BindFragmentStorageBuffers(device, 0, &noBuffer, 1);
		Check(bindings.m_AreResourcesDirty, "destroying a bound buffer marks the sets dirty");
		bindings.m_AreResourcesDirty = false;
		BindFragmentStorageBuffers(device, 0, &buffers[1], 1);
		Check(bindings.m_AreResourcesDirty, "a destroyed buffer bound again marks the sets dirty");
		const SamplerHandle sampler = CreateSampler(device, { .m_DebugName = "LimitsSampler" });
		BindFragmentTextures(device, 0, &textures[0], &sampler, 1);
		bindings.m_AreResourcesDirty = false;
		DestroySampler(device, sampler);
		Check(bindings.m_AreResourcesDirty, "destroying a bound sampler marks the sets dirty");
		DestroyTexture(device, textures[0]);
		DestroyBuffer(device, buffers[0]);
	}

	// Native Vulkan only: the read-write resources are bound for the whole compute pass, so destroying one must empty
	// its slot and mark the compute sets. The flag is cleared by hand where a dispatch would clear it.
	void CheckDestroyedReadWriteResourcesLeaveTheSets(Device& device)
	{
		if (device.m_Backend != DeviceBackend::VULKAN)
		{
			return;
		}
		std::printf("Destroyed read-write resources\n");
		const vulkan::VulkanDevice& vk = *device.m_Vulkan;
		vulkan::StageBindings& bindings = device.m_Vulkan->m_Stages[vulkan::STAGE_COMPUTE];
		const TextureHandle texture = CreateTexture
		(
			device,
			{ .m_DebugName = "LimitsStorageTexture",
			  .m_Width = TEXTURE_SIZE,
			  .m_Height = TEXTURE_SIZE,
			  .m_Format = TextureFormat::R32F,
			  .m_IsComputeWritable = true }
		);
		const BufferHandle buffer = CreateBuffer
		(
			device,
			{
				.m_DebugName = "LimitsStorageBuffer",
				.m_Size = BUFFER_BYTES,
				.m_Usage = BUFFER_USAGE_COMPUTE_WRITE,
			}
		);
		if (BeginFrame(device))
		{
			if (BeginComputePass(device, &texture, 1, &buffer, 1))
			{
				bindings.m_AreResourcesDirty = false;
				DestroyTexture(device, texture);
				Check(bindings.m_AreResourcesDirty, "destroying a read-write texture marks the compute sets dirty");
				Check(core::IsNullHandle(vk.m_ComputeReadWriteTextures[0]), "its read-write slot is empty");
				bindings.m_AreResourcesDirty = false;
				DestroyBuffer(device, buffer);
				Check(bindings.m_AreResourcesDirty, "destroying a read-write buffer marks the compute sets dirty");
				Check(core::IsNullHandle(vk.m_ComputeReadWrite[0]), "its read-write slot is empty");
				EndComputePass(device);
			}
			else
			{
				Check(false, "BeginComputePass");
			}
			Check(EndFrame(device, {}, nullptr), "frame submitted");
		}
		else
		{
			Check(false, "BeginFrame");
		}
		DestroyTexture(device, texture); // both do nothing when the checks above destroyed them
		DestroyBuffer(device, buffer);
	}

	// Binding the compute pipeline already bound records nothing, so the compute sets stay clean; the slot and the
	// generation together decide "already bound". The flag is cleared by hand where a dispatch would clear it.
	void CheckBoundComputePipelineIsKept(Device& device, const char* shaderDirectory)
	{
		std::vector<u8> spirv;
		std::vector<u8> dxil;
		if (!ReadShaderBlobPair(shaderDirectory, "Particles", "CSReset", spirv, dxil))
		{
			std::printf("  skipped: shader blobs not built here (they need DXC)\n");
			return;
		}
		const ComputePipelineDesc desc =
		{ .m_DebugName = "LimitsComputePipeline",
		  .m_EntryPoint = "CSReset",
		  .m_Spirv = spirv.data(),
		  .m_SpirvSize = static_cast<u32>(spirv.size()),
		  .m_Dxil = dxil.data(),
		  .m_DxilSize = static_cast<u32>(dxil.size()),
		  .m_ReadWriteStorageBufferCount = PARTICLE_READ_WRITE_BUFFER_COUNT,
		  .m_UniformBufferCount = 1 };
		const vulkan::VulkanDevice& vk = *device.m_Vulkan;
		vulkan::StageBindings& bindings = device.m_Vulkan->m_Stages[vulkan::STAGE_COMPUTE];
		const ComputePipelineHandle first = CreateComputePipeline(device, desc);
		ComputePipelineHandle second;
		Check(!core::IsNullHandle(first), "compute pipeline created");
		if (!core::IsNullHandle(first) && BeginFrame(device))
		{
			if (BeginComputePass(device, nullptr, 0, nullptr, 0))
			{
				BindComputePipeline(device, first);
				bindings.m_AreResourcesDirty = false;
				BindComputePipeline(device, first);
				Check(!bindings.m_AreResourcesDirty, "the same compute pipeline keeps the sets");
				DestroyComputePipeline(device, first);
				second = CreateComputePipeline(device, desc);
				Check
				(
					second.m_Index == first.m_Index && second.m_Generation != first.m_Generation,
					"the new compute pipeline takes the destroyed one's slot"
				);
				BindComputePipeline(device, second);
				Check
				(
					bindings.m_AreResourcesDirty && vk.m_ComputePipelineGeneration == second.m_Generation,
					"a compute pipeline in a reused slot is bound"
				);
				EndComputePass(device);
			}
			else
			{
				Check(false, "BeginComputePass");
			}
			if (BeginComputePass(device, nullptr, 0, nullptr, 0))
			{
				bindings.m_AreResourcesDirty = false;
				BindComputePipeline(device, second);
				Check(bindings.m_AreResourcesDirty, "the first compute bind of a new pass is recorded");
				EndComputePass(device);
			}
			else
			{
				Check(false, "second BeginComputePass");
			}
			Check(EndFrame(device, {}, nullptr), "frame submitted");
		}
		DestroyComputePipeline(device, first); // does nothing when destroyed above
		DestroyComputePipeline(device, second);
	}

	// The same for the graphics pipeline, which the vertex and the fragment stage's sets both depend on.
	void CheckBoundGraphicsPipelineIsKept(Device& device, const char* shaderDirectory)
	{
		std::vector<u8> vertexSpirv;
		std::vector<u8> vertexDxil;
		std::vector<u8> fragmentSpirv;
		std::vector<u8> fragmentDxil;
		if (!ReadShaderBlobPair(shaderDirectory, "Particles", "VSParticle", vertexSpirv, vertexDxil) ||
			!ReadShaderBlobPair(shaderDirectory, "Particles", "PSParticle", fragmentSpirv, fragmentDxil))
		{
			std::printf("  skipped: shader blobs not built here (they need DXC)\n");
			return;
		}
		const ShaderHandle vertexShader = CreateShader
		(
			device,
			{ .m_DebugName = "LimitsVertexShader",
			  .m_Stage = ShaderStage::VERTEX,
			  .m_EntryPoint = "VSParticle",
			  .m_Spirv = vertexSpirv.data(),
			  .m_SpirvSize = static_cast<u32>(vertexSpirv.size()),
			  .m_Dxil = vertexDxil.data(),
			  .m_DxilSize = static_cast<u32>(vertexDxil.size()),
			  .m_StorageBufferCount = PARTICLE_VERTEX_BUFFER_COUNT,
			  .m_UniformBufferCount = 1 }
		);
		const ShaderHandle fragmentShader = CreateShader
		(
			device,
			{ .m_DebugName = "LimitsFragmentShader",
			  .m_Stage = ShaderStage::FRAGMENT,
			  .m_EntryPoint = "PSParticle",
			  .m_Spirv = fragmentSpirv.data(),
			  .m_SpirvSize = static_cast<u32>(fragmentSpirv.size()),
			  .m_Dxil = fragmentDxil.data(),
			  .m_DxilSize = static_cast<u32>(fragmentDxil.size()) }
		);
		GraphicsPipelineDesc desc;
		desc.m_DebugName = "LimitsGraphicsPipeline";
		desc.m_VertexShader = vertexShader;
		desc.m_FragmentShader = fragmentShader;
		desc.m_DepthFormat = TextureFormat::NONE; // the pass below has a colour target only
		desc.m_IsDepthTestEnabled = false;
		desc.m_IsDepthWriteEnabled = false;
		const TextureHandle target = CreateSmallTexture(device);
		RenderPassDesc passDesc;
		passDesc.m_DebugName = "LimitsPass";
		passDesc.m_ColorCount = 1;
		passDesc.m_Colors[0] = { .m_Texture = target };
		const vulkan::VulkanDevice& vk = *device.m_Vulkan;
		vulkan::StageBindings& vertexBindings = device.m_Vulkan->m_Stages[vulkan::STAGE_VERTEX];
		vulkan::StageBindings& fragmentBindings = device.m_Vulkan->m_Stages[vulkan::STAGE_FRAGMENT];
		const GraphicsPipelineHandle first = CreateGraphicsPipeline(device, desc);
		GraphicsPipelineHandle second;
		Check(!core::IsNullHandle(first), "graphics pipeline created");
		if (!core::IsNullHandle(first) && BeginFrame(device))
		{
			if (BeginRenderPass(device, passDesc))
			{
				BindGraphicsPipeline(device, first);
				vertexBindings.m_AreResourcesDirty = false;
				fragmentBindings.m_AreResourcesDirty = false;
				BindGraphicsPipeline(device, first);
				Check
				(
					!vertexBindings.m_AreResourcesDirty && !fragmentBindings.m_AreResourcesDirty,
					"the same graphics pipeline keeps the sets"
				);
				DestroyGraphicsPipeline(device, first);
				second = CreateGraphicsPipeline(device, desc);
				Check
				(
					second.m_Index == first.m_Index && second.m_Generation != first.m_Generation,
					"the new graphics pipeline takes the destroyed one's slot"
				);
				BindGraphicsPipeline(device, second);
				Check
				(
					vertexBindings.m_AreResourcesDirty && fragmentBindings.m_AreResourcesDirty &&
						vk.m_GraphicsPipelineGeneration == second.m_Generation,
					"a graphics pipeline in a reused slot is bound"
				);
				EndRenderPass(device);
			}
			else
			{
				Check(false, "BeginRenderPass");
			}
			if (BeginRenderPass(device, passDesc))
			{
				vertexBindings.m_AreResourcesDirty = false;
				fragmentBindings.m_AreResourcesDirty = false;
				BindGraphicsPipeline(device, second);
				Check
				(
					vertexBindings.m_AreResourcesDirty && fragmentBindings.m_AreResourcesDirty,
					"the first graphics bind of a new pass is recorded"
				);
				EndRenderPass(device);
			}
			else
			{
				Check(false, "second BeginRenderPass");
			}
			Check(EndFrame(device, {}, nullptr), "frame submitted");
		}
		DestroyGraphicsPipeline(device, first); // does nothing when destroyed above
		DestroyGraphicsPipeline(device, second);
		DestroyTexture(device, target);
		DestroyShader(device, vertexShader);
		DestroyShader(device, fragmentShader);
	}

	// Native Vulkan only: the early return of the two pipeline binds.
	void CheckBoundPipelinesAreKept(Device& device)
	{
		if (device.m_Backend != DeviceBackend::VULKAN)
		{
			return;
		}
		std::printf("Bound pipelines\n");
		char shaderDirectory[SHADER_DIRECTORY_CAPACITY];
		DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		CheckBoundComputePipelineIsKept(device, shaderDirectory);
		CheckBoundGraphicsPipelineIsKept(device, shaderDirectory);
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
	Device device;
	if (!render::gputest::CreateTestDevice(device, options))
	{
		return EXIT_SKIPPED;
	}
	std::printf("Device limits on %s\n", GetBackendName(device));
	CheckCaps(device);
	CheckBindlessSlotsWaitForTheFrame(device);
	CheckUnchangedBindsStayClean(device);
	CheckDestroyedReadWriteResourcesLeaveTheSets(device);
	CheckBoundPipelinesAreKept(device);
	const u32 validationMessages = GetValidationMessageCount(device);
	std::printf("  validation messages: %u\n", validationMessages);
	Check(validationMessages == 0, "no validation messages");
	DestroyDevice(device);
	return render::gputest::FinishTest(g_FailureCount);
}
