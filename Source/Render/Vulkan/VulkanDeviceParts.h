// Source/Render/Vulkan/VulkanDeviceParts.h
// What the .cpp files of the native Vulkan device share and nothing outside them needs: binding numbers, the structs of
// device creation and the functions one of these files calls in another.

#pragma once

#include "VulkanDevice.h"

namespace render
{
	namespace vulkan
	{
		inline constexpr u32 BINDLESS_BINDING_TEXTURES = 0;

		inline constexpr u32 BINDLESS_BINDING_SAMPLERS = 1;

		inline constexpr u32 BINDLESS_BINDING_BUFFERS = 2;

		inline constexpr u32 NO_SET_LAYOUT = ~0u; // FindOrCreateSetLayout failed

		// a queue family that was not found (the same value as VK_QUEUE_FAMILY_IGNORED)
		inline constexpr u32 NO_QUEUE_FAMILY = ~0u;

		// Queue families: graphics (graphics + compute) and, for the async-compute tier, a compute family without graphics.
		struct QueueChoice
		{
			u32 m_Graphics = NO_QUEUE_FAMILY;
			u32 m_AsyncCompute = NO_QUEUE_FAMILY;
			u32 m_GraphicsTimestampBits = 0;
		};

		// Every feature structure the probe reads and the device creation enables, chained once.
		struct FeatureChain
		{
			VkPhysicalDeviceFeatures2 m_Features2 =
			{
				.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
			};
			VkPhysicalDeviceVulkan11Features m_Vulkan11 =
			{
				.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
			};
			VkPhysicalDeviceVulkan12Features m_Vulkan12 =
			{
				.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
			};
			VkPhysicalDeviceVulkan13Features m_Vulkan13 =
			{
				.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
			};
			VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR m_LocalRead =
			{
				.sType =
				VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR,
			};
		};

		// What the instance probe decided: the validation layer to load and whether debug utils are used.
		struct InstanceProbe
		{
			bool m_WantsValidation = false;
			bool m_HasValidation = false;
			bool m_UseDebugUtils = false;
			VkLayerProperties m_ValidationProperties = {};
		};

		// What a physical device supports: the feature chain, the subgroup limits and the optional extension.
		struct DeviceSupport
		{
			FeatureChain m_Features;
			VkPhysicalDeviceSubgroupProperties m_Subgroup =
			{
				.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES,
			};
			VkPhysicalDeviceVulkan12Properties m_Properties12 =
			{
				.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES,
			};
			bool m_HasLocalRead = false;
		};

		// VulkanDeviceSelect.cpp: the instance, the physical device, its queue families, tiers and capabilities.
		void WriteReason(char* reason, u32 reasonSize, const char* text);

		QueueChoice ChooseQueues(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface = VK_NULL_HANDLE);

		void LinkFeatureChain(FeatureChain& chain, bool hasLocalRead);

		bool ProbeInstance(const DeviceDesc& desc, InstanceProbe& probe);

		bool CreateInstance(VulkanDevice& vk, const InstanceProbe& probe, SDL_Window* presentationWindow);

		void SetupValidation(VulkanDevice& vk, const InstanceProbe& probe);

		VkPhysicalDevice ChoosePhysicalDevice(VkInstance instance, VkSurfaceKHR surface, char* rejection, u32 rejectionSize);

		void QueryDeviceSupport(VkPhysicalDevice chosen, DeviceSupport& support);

		u32 ProbeTiers(const VulkanDevice& vk, const DeviceSupport& support, const QueueChoice& queues, bool useDebugUtils);

		void ResolveTiers(Capabilities& capabilities, u32 probed, u32 disabledTiers);

		void FillCapabilities(Capabilities& capabilities, const VulkanDevice& vk);

		// VulkanDevice.cpp: descriptor pools, the frame-data ring and destroys that wait for their frame.
		bool CreateDescriptorPool(VulkanDevice& vk, u32 maxSets, VkDescriptorPoolCreateFlags flags, VkDescriptorPool* pool);

		bool IsUniformOnly(const SetLayoutKey& key);

		void DestroyFrameDataRing(VulkanDevice& vk, FrameDataRing& ring);

		bool CreateFrameDataRing(VulkanDevice& vk, u32 capacity, FrameDataRing& ring);

		VkDescriptorSet AllocateUniformSet
		(
			VulkanDevice& vk,
			const FrameDataRing& ring,
			VkDescriptorSetLayout layout,
			u32 uniformCount
		);

		void DestroyOrDefer(VulkanDevice& vk, const DeferredDestroy& item);

		// VulkanPipelines.cpp
		u32 FindOrCreateSetLayout(VulkanDevice& vk, const SetLayoutKey& key);

		// VulkanResources.cpp
		VkSampleCountFlagBits ToVulkanSampleCount(u32 count);
	} // namespace vulkan
} // namespace render
