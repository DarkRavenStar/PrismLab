// Source/Render/Tests/ValidationProbeGPUTest.cpp
// Proof that the native Vulkan validation layer is active.
//
// Why:
//   - Every other GPU test passes when the layer reports nothing, which is also what a layer that never loaded reports.
//
// How it works:
//   - This program makes the layer report two deliberate faults and checks that GetValidationMessageCount grows.
//   - It also checks that a correct use of the same calls adds nothing.
//
// The two faults:
//   - A core validation error (a buffer of size 0), proving the layer and the message callback.
//   - A synchronization hazard: two transfer writes to one buffer in one command buffer with no barrier between them.
//     It proves synchronization validation. The control is the same two writes with a barrier between them.
//
// Environment:
//   - It sets the validation environment itself, so every run of it checks the layer.
//   - With --use-environment it sets nothing and checks the environment it was started with.
//     The CTest entry gives it PRISMLAB_GPU_SYNC_VALIDATION_ENVIRONMENT.
//
// It skips (exit code 77) when the layer is not installed, so a machine without it never counts this program as passed.

#include <cstdio>
#include <cstring>

#include "SDL3/SDL.h"

#include "GPUTestSupport.h"

#include "Render/Device.h"
#include "Render/Vulkan/VulkanDevice.h"
#include "Render/Vulkan/VulkanMemory.h"

namespace
{
	constexpr const char* ENVIRONMENT_ENABLED = "1";
	constexpr const char* SYNC_VALIDATION_FEATURE = "VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT";
	constexpr VkDeviceSize PROBE_BUFFER_BYTES = 256;
	constexpr u32 FILL_VALUE_FIRST = 0x11111111u;
	constexpr u32 FILL_VALUE_SECOND = 0x22222222u;

	u32 g_FailureCount = 0;

	void Check(bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		g_FailureCount += ok ? 0u : 1u;
	}

	// The process environment itself (the layer reads it with getenv; SDL_GetEnvironment() is SDL's own copy, which the layer
	// never sees).
	bool SetEnvironment(const char* name, const char* value)
	{
		return SDL_setenv_unsafe(name, value, 1) == 0;
	}

	// A zero-sized buffer is invalid usage (VUID-VkBufferCreateInfo-size-00912): the layer must report it.
	u32 MessagesFromZeroSizedBuffer(render::Device& device)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const u32 before = render::GetValidationMessageCount(device);
		const VkBufferCreateInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
			.size = 0,
			.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
			.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		};

		VkBuffer buffer = VK_NULL_HANDLE;

		if (vkCreateBuffer(vk.m_Device, &info, vk.m_AllocationCallbacks, &buffer) == VK_SUCCESS)
		{
			vkDestroyBuffer(vk.m_Device, buffer, vk.m_AllocationCallbacks);
		}

		return render::GetValidationMessageCount(device) - before;
	}

	// Records two transfer writes to the same bytes in one command buffer, with a barrier when `isBarrierRecorded`,
	// and returns how many messages the layer reported while it was recording (nothing is submitted).
	u32 MessagesFromTwoWrites(render::Device& device, bool isBarrierRecorded)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		VkBuffer buffer = VK_NULL_HANDLE;
		VmaAllocation allocation = nullptr;

		if (!render::vulkan::CreateDeviceBuffer(vk, PROBE_BUFFER_BYTES, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &buffer, &allocation))
		{
			return ~0u;
		}

		const VkCommandPoolCreateInfo poolInfo =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
			.queueFamilyIndex = vk.m_Graphics.m_Family,
		};

		VkCommandPool pool = VK_NULL_HANDLE;
		VkCommandBuffer commands = VK_NULL_HANDLE;
		u32 messages = ~0u;

		if (vkCreateCommandPool(vk.m_Device, &poolInfo, vk.m_AllocationCallbacks, &pool) == VK_SUCCESS)
		{
			const VkCommandBufferAllocateInfo allocate =
			{
				.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
				.commandPool = pool,
				.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
				.commandBufferCount = 1,
			};

			const VkCommandBufferBeginInfo begin =
			{
				.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
				.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
			};

			if (vkAllocateCommandBuffers(vk.m_Device, &allocate, &commands) == VK_SUCCESS &&
				vkBeginCommandBuffer(commands, &begin) == VK_SUCCESS)
			{
				const u32 before = render::GetValidationMessageCount(device);
				vkCmdFillBuffer(commands, buffer, 0, PROBE_BUFFER_BYTES, FILL_VALUE_FIRST);

				if (isBarrierRecorded)
				{
					const VkBufferMemoryBarrier2 barrier =
					{
						.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
						.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
						.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
						.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
						.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
						.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
						.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
						.buffer = buffer,
						.offset = 0,
						.size = PROBE_BUFFER_BYTES,
					};

					const VkDependencyInfo dependency =
					{
						.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
						.bufferMemoryBarrierCount = 1,
						.pBufferMemoryBarriers = &barrier,
					};

					vkCmdPipelineBarrier2(commands, &dependency);
				}

				vkCmdFillBuffer(commands, buffer, 0, PROBE_BUFFER_BYTES, FILL_VALUE_SECOND);
				messages = render::GetValidationMessageCount(device) - before;
				vkEndCommandBuffer(commands);
			}

			vkDestroyCommandPool(vk.m_Device, pool, vk.m_AllocationCallbacks);
		}

		render::vulkan::DestroyMappedBuffer(vk, buffer, allocation);

		return messages;
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	render::gputest::CommonOptions options;
	// --use-environment: the caller's environment alone (CTest's), nothing set here
	bool isEnvironmentGiven = false;

	for (int i = 1; i < argc; ++i)
	{
		if (std::strcmp(argv[i], "--use-environment") == 0)
		{
			isEnvironmentGiven = true;
			continue;
		}

		render::gputest::ParseCommonOption(argc, argv, i, options);
	}

	if (options.m_Backend == nullptr || std::strcmp(options.m_Backend, "vulkan") != 0)
	{
		std::printf("SKIP: the validation layer belongs to native Vulkan (--backend vulkan)\n");

		return render::gputest::EXIT_SKIPPED;
	}

	// Synchronization validation: the loader-wide feature list (VK_LAYER_ENABLES) and the layer's own setting.
	if (!isEnvironmentGiven &&
		(!SetEnvironment("PRISMLAB_VULKAN_VALIDATION", ENVIRONMENT_ENABLED) ||
		 !SetEnvironment("VK_LAYER_ENABLES", SYNC_VALIDATION_FEATURE) ||
		 !SetEnvironment("VK_KHRONOS_VALIDATION_VALIDATE_SYNC", "true")))
	{
		std::printf("FAIL: cannot set the validation environment: %s\n", SDL_GetError());

		return 1;
	}

	render::Device device;

	if (!render::gputest::CreateTestDevice(device, options))
	{
		return render::gputest::EXIT_SKIPPED;
	}

	if (!render::IsValidationActive(device))
	{
		std::printf("SKIP: the Khronos validation layer is not installed or has no message callback\n");

		render::DestroyDevice(device);

		return render::gputest::EXIT_SKIPPED;
	}

	Check(true, "validation layer loaded with its message callback");

	// Controls first: correct use adds nothing, so a growing count below is the layer's reaction to the fault.
	const u32 controlMessages = MessagesFromTwoWrites(device, true);
	std::printf("  two writes with a barrier between them: %u message(s)\n", controlMessages);
	Check(controlMessages == 0, "two writes with a barrier between them: no message");

	const u32 coreMessages = MessagesFromZeroSizedBuffer(device);
	std::printf("  zero-sized buffer: %u message(s)\n", coreMessages);
	Check(coreMessages >= 1, "the layer reports a buffer of size 0");

	const u32 hazardMessages = MessagesFromTwoWrites(device, false);
	std::printf("  two writes, no barrier: %u message(s)\n", hazardMessages);
	Check(hazardMessages >= 1 && hazardMessages != ~0u, "synchronization validation reports a write-after-write hazard");

	render::DestroyDevice(device);

	return render::gputest::FinishTest(g_FailureCount);
}
