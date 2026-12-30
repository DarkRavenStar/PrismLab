// Source/Render/Vulkan/VulkanDeviceSelect.cpp
// Native Vulkan backend, choosing the device: the instance and its validation, the physical device and its queue
// families, the baseline check, the tier probe and the capabilities.

#include <cstdio>
#include <cstring>
#include <vector>

#include "SDL3/SDL.h"
#include "SDL3/SDL_vulkan.h"

#include "VulkanBindlessLimits.h"
#include "VulkanDeviceParts.h"
#include "VulkanTilePolicy.h"

#include "Core/Log.h"

namespace
{

	constexpr u32 REQUIRED_API_VERSION = VK_API_VERSION_1_3;

	constexpr const char* VALIDATION_LAYER = "VK_LAYER_KHRONOS_validation";

	// "1": load the validation layer even when DeviceDesc::m_IsDebugMode is off
	constexpr const char* VALIDATION_ENVIRONMENT = "PRISMLAB_VULKAN_VALIDATION";

#if defined(__ANDROID__)
	// The Android emulator's Vulkan driver (vulkan.ranchu.so) crashes inside vkSetDebugUtilsObjectNameEXT although it lists
	// VK_EXT_debug_utils, so on Android object names and labels are used only when validation was asked for.
	constexpr bool USE_DEBUG_UTILS_WITHOUT_VALIDATION = false;
#else
	constexpr bool USE_DEBUG_UTILS_WITHOUT_VALIDATION = true;
#endif

	// What the wave-ops tier needs in compute shaders: electing one lane is a basic subgroup operation, counting and
	// ranking lanes and reading the first lane's value are ballot operations.
	constexpr VkSubgroupFeatureFlags WAVE_OPS_SUBGROUP_OPERATIONS =
		VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_BALLOT_BIT;

	bool HasExtension(const std::vector<VkExtensionProperties>& extensions, const char* name)
	{
		for (const VkExtensionProperties& extension : extensions)
		{
			if (std::strcmp(extension.extensionName, name) == 0)
			{
				return true;
			}
		}

		return false;
	}

	VKAPI_ATTR VkBool32 VKAPI_CALL OnValidationMessage
	(
		VkDebugUtilsMessageSeverityFlagBitsEXT severity,
		VkDebugUtilsMessageTypeFlagsEXT types,
		const VkDebugUtilsMessengerCallbackDataEXT* data,
		void* user
	)
	{
		MARK_UNUSED(types);
		render::vulkan::VulkanDevice* vk = static_cast<render::vulkan::VulkanDevice*>(user);
		vk->m_ValidationMessages.fetch_add(1, std::memory_order_relaxed);

		if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0)
		{
			CORE_LOG_ERROR("vulkan: %s", data->pMessage);
		}
		else
		{
			CORE_LOG_WARNING("vulkan: %s", data->pMessage);
		}

		return VK_FALSE;
	}

	// True when the family can present to the surface (always true without a surface).
	bool CanFamilyPresent(VkPhysicalDevice physicalDevice, u32 family, VkSurfaceKHR surface)
	{
		if (surface == VK_NULL_HANDLE)
		{
			return true;
		}

		VkBool32 canPresent = VK_FALSE;
		MARK_UNUSED(vkGetPhysicalDeviceSurfaceSupportKHR(physicalDevice, family, surface, &canPresent));

		return canPresent == VK_TRUE;
	}

	bool SupportsFormat(VkPhysicalDevice physicalDevice, VkFormat format, VkFormatFeatureFlags wanted)
	{
		VkFormatProperties properties = {};
		vkGetPhysicalDeviceFormatProperties(physicalDevice, format, &properties);

		return (properties.optimalTilingFeatures & wanted) == wanted;
	}

	// Looks the validation layer up among the installed layers and warns when it is missing.
	void FindValidationLayer(render::vulkan::InstanceProbe& probe)
	{
		u32 layerCount = 0;
		vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
		std::vector<VkLayerProperties> layers(layerCount);
		vkEnumerateInstanceLayerProperties(&layerCount, layers.data());

		for (const VkLayerProperties& layer : layers)
		{
			const bool isValidationLayer = std::strcmp(layer.layerName, VALIDATION_LAYER) == 0;

			if (!probe.m_HasValidation && isValidationLayer)
			{
				probe.m_HasValidation = true;
				probe.m_ValidationProperties = layer;
			}
		}

		if (!probe.m_HasValidation)
		{
			CORE_LOG_WARNING("render: Vulkan validation requested but %s is not installed", VALIDATION_LAYER);
		}
	}

	// Appends `name` to `list` only when not already present.
	void AppendUniqueExtension(std::vector<const char*>& list, const char* name)
	{
		if (name == nullptr)
		{
			return;
		}

		for (const char* existing : list)
		{
			if (std::strcmp(existing, name) == 0)
			{
				return;
			}
		}

		list.push_back(name);
	}

	// True when `candidate` supports VK_KHR_swapchain and `graphicsFamily` can present to `surface`.
	bool SupportsSurfacePresentation
	(
		VkPhysicalDevice candidate,
		u32 graphicsFamily,
		VkSurfaceKHR surface,
		const char*& rejection
	)
	{
		u32 extensionCount = 0;
		vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount, nullptr);
		std::vector<VkExtensionProperties> extensions(extensionCount);
		vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount, extensions.data());

		if (!HasExtension(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME))
		{
			rejection = "no device supports VK_KHR_swapchain";

			return false;
		}

		VkBool32 isPresentSupported = VK_FALSE;

		const VkResult supportResult =
			vkGetPhysicalDeviceSurfaceSupportKHR(candidate, graphicsFamily, surface, &isPresentSupported);

		if (supportResult != VK_SUCCESS || isPresentSupported != VK_TRUE)
		{
			rejection = "graphics queue family cannot present to the window surface";

			return false;
		}

		u32 formatCount = 0;
		u32 presentModeCount = 0;
		vkGetPhysicalDeviceSurfaceFormatsKHR(candidate, surface, &formatCount, nullptr);
		vkGetPhysicalDeviceSurfacePresentModesKHR(candidate, surface, &presentModeCount, nullptr);

		if (formatCount == 0 || presentModeCount == 0)
		{
			rejection = "window surface reports no formats or present modes";

			return false;
		}

		return true;
	}

	render::DeviceType ToDeviceType(VkPhysicalDeviceType type)
	{
		switch (type)
		{
			case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return render::DeviceType::INTEGRATED_GPU;
			case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return render::DeviceType::DISCRETE_GPU;
			case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return render::DeviceType::VIRTUAL_GPU;
			case VK_PHYSICAL_DEVICE_TYPE_CPU: return render::DeviceType::CPU;
			default: return render::DeviceType::OTHER;
		}
	}

	// The format-support flags of the capabilities. ChooseTextureFormat reads only the flags of the compressed formats.
	void FillFormatCapabilities(render::Capabilities& capabilities, VkPhysicalDevice chosen)
	{
		CORE_ASSERT(chosen != VK_NULL_HANDLE);

		constexpr VkFormatFeatureFlags COLOR_FEATURES =
			VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
		capabilities.m_SupportsRgba8Color = SupportsFormat(chosen, VK_FORMAT_R8G8B8A8_UNORM, COLOR_FEATURES);

		constexpr VkFormatFeatureFlags DEPTH_FEATURES =
			VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
		capabilities.m_SupportsD32FDepth = SupportsFormat(chosen, VK_FORMAT_D32_SFLOAT, DEPTH_FEATURES);

		capabilities.m_SupportsRgba32FColor =
			SupportsFormat(chosen, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);

		capabilities.m_SupportsRgba16FColor = SupportsFormat(chosen, VK_FORMAT_R16G16B16A16_SFLOAT, COLOR_FEATURES);

		// The viewer's HDR passes blend into it and the post passes sample it bilinearly.
		constexpr VkFormatFeatureFlags BLENDED_FILTERED_COLOR_FEATURES =
			COLOR_FEATURES | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
		capabilities.m_SupportsRg11b10fColor =
			SupportsFormat(chosen, VK_FORMAT_B10G11R11_UFLOAT_PACK32, BLENDED_FILTERED_COLOR_FEATURES);

		capabilities.m_SupportsIndirectDraw = true;
		// Compressed texture formats: sampled in 2D with linear filtering.
		constexpr VkFormatFeatureFlags SAMPLED_FEATURES =
			VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
		capabilities.m_SupportsBC7 = SupportsFormat(chosen, VK_FORMAT_BC7_UNORM_BLOCK, SAMPLED_FEATURES) &&
			SupportsFormat(chosen, VK_FORMAT_BC7_SRGB_BLOCK, SAMPLED_FEATURES);

		capabilities.m_SupportsBC5 = SupportsFormat(chosen, VK_FORMAT_BC5_UNORM_BLOCK, SAMPLED_FEATURES);

		capabilities.m_SupportsBC4 = SupportsFormat(chosen, VK_FORMAT_BC4_UNORM_BLOCK, SAMPLED_FEATURES);

		capabilities.m_SupportsAstc4x4 = SupportsFormat(chosen, VK_FORMAT_ASTC_4x4_UNORM_BLOCK, SAMPLED_FEATURES) &&
			SupportsFormat(chosen, VK_FORMAT_ASTC_4x4_SRGB_BLOCK, SAMPLED_FEATURES);
	}
} // namespace

namespace render
{
	namespace vulkan
	{
		void WriteReason(char* reason, u32 reasonSize, const char* text)
		{
			if (reason != nullptr && reasonSize > 0)
			{
				std::snprintf(reason, reasonSize, "%s", text);
			}
		}

		QueueChoice ChooseQueues(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface)
		{
			u32 count = 0;
			vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &count, nullptr);
			std::vector<VkQueueFamilyProperties> families(count);
			vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &count, families.data());
			QueueChoice choice;

			for (u32 i = 0; i < count; ++i)
			{
				const VkQueueFlags flags = families[i].queueFlags;
				const bool isGraphics = (flags & VK_QUEUE_GRAPHICS_BIT) != 0 && (flags & VK_QUEUE_COMPUTE_BIT) != 0;

				if (isGraphics && choice.m_Graphics == NO_QUEUE_FAMILY)
				{
					const bool canPresent = CanFamilyPresent(physicalDevice, i, surface);

					if (canPresent)
					{
						choice.m_Graphics = i;
						choice.m_GraphicsTimestampBits = families[i].timestampValidBits;
					}
				}

				if ((flags & VK_QUEUE_COMPUTE_BIT) != 0 &&
					(flags & VK_QUEUE_GRAPHICS_BIT) == 0 &&
					choice.m_AsyncCompute == NO_QUEUE_FAMILY)
				{
					choice.m_AsyncCompute = i;
				}
			}

			return choice;
		}

		void LinkFeatureChain(FeatureChain& chain, bool hasLocalRead)
		{
			chain.m_Features2.pNext = &chain.m_Vulkan11;
			chain.m_Vulkan11.pNext = &chain.m_Vulkan12;
			chain.m_Vulkan12.pNext = &chain.m_Vulkan13;
			chain.m_Vulkan13.pNext = hasLocalRead ? &chain.m_LocalRead : nullptr;
			chain.m_LocalRead.pNext = nullptr;
		}

		// Reads the loader's version, extensions and validation layer; false when the loader is older than 1.3.
		bool ProbeInstance(const render::DeviceDesc& desc, InstanceProbe& probe)
		{
			u32 instanceVersion = VK_API_VERSION_1_0;

			if (vkEnumerateInstanceVersion != nullptr)
			{
				vkEnumerateInstanceVersion(&instanceVersion);
			}

			if (instanceVersion < REQUIRED_API_VERSION)
			{
				return false;
			}

			u32 extensionCount = 0;
			vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr);
			std::vector<VkExtensionProperties> instanceExtensions(extensionCount);
			vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, instanceExtensions.data());

			const bool hasDebugUtils = HasExtension(instanceExtensions, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);

			const char* validationEnvironment = SDL_getenv(VALIDATION_ENVIRONMENT);
			probe.m_WantsValidation =
				desc.m_IsDebugMode ||
				(validationEnvironment != nullptr &&
					std::strcmp(validationEnvironment, "1") == 0);

			if (probe.m_WantsValidation)
			{
				FindValidationLayer(probe);
			}

			probe.m_UseDebugUtils = hasDebugUtils &&
				(desc.m_DisabledTiers & render::DEVICE_TIER_DEBUG_LABELS) == 0 &&
				(USE_DEBUG_UTILS_WITHOUT_VALIDATION || probe.m_WantsValidation);

			return true;
		}

		// vkCreateInstance with the probed layer, debug extension and (when presenting) SDL's surface extensions.
		bool CreateInstance(render::vulkan::VulkanDevice& vk, const InstanceProbe& probe, SDL_Window* presentationWindow)
		{
			std::vector<const char*> enabledInstanceExtensions;

			if (presentationWindow != nullptr)
			{
				Uint32 sdlExtensionCount = 0;
				const char* const* sdlExtensions = SDL_Vulkan_GetInstanceExtensions(&sdlExtensionCount);

				if (sdlExtensions == nullptr || sdlExtensionCount == 0)
				{
					CORE_LOG_INFO("render: SDL_Vulkan_GetInstanceExtensions failed: %s", SDL_GetError());

					return false;
				}

				for (Uint32 i = 0; i < sdlExtensionCount; ++i)
				{
					AppendUniqueExtension(enabledInstanceExtensions, sdlExtensions[i]);
				}
			}

			if (probe.m_UseDebugUtils)
			{
				AppendUniqueExtension(enabledInstanceExtensions, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
			}

			const VkApplicationInfo application =
			{
				.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
				.pApplicationName = "PrismLab",
				.applicationVersion = 1,
				.pEngineName = "PrismLab",
				.engineVersion = 1,
				.apiVersion = REQUIRED_API_VERSION,
			};

			const VkInstanceCreateInfo instanceInfo =
			{
				.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
				.pApplicationInfo = &application,
				.enabledLayerCount = probe.m_HasValidation ? 1u : 0u,
				.ppEnabledLayerNames = &VALIDATION_LAYER,
				.enabledExtensionCount = static_cast<u32>(enabledInstanceExtensions.size()),
				.ppEnabledExtensionNames = enabledInstanceExtensions.empty() ? nullptr : enabledInstanceExtensions.data(),
			};

			const VkResult instanceResult = vkCreateInstance(&instanceInfo, vk.m_AllocationCallbacks, &vk.m_Instance);

			if (instanceResult != VK_SUCCESS)
			{
				CORE_LOG_INFO("render: vkCreateInstance returned %d", static_cast<int>(instanceResult));

				return false;
			}

			return true;
		}

		// Creates the validation messenger when the layer and debug utils are both available, and warns when validation stays off.
		void SetupValidation(render::vulkan::VulkanDevice& vk, const InstanceProbe& probe)
		{
			CORE_ASSERT(vk.m_Instance != VK_NULL_HANDLE);

			vk.m_HasDebugUtils = probe.m_UseDebugUtils &&
				vkSetDebugUtilsObjectNameEXT != nullptr &&
				vkCmdBeginDebugUtilsLabelEXT != nullptr &&
				vkCmdEndDebugUtilsLabelEXT != nullptr;

			if (probe.m_HasValidation && probe.m_UseDebugUtils && vkCreateDebugUtilsMessengerEXT != nullptr)
			{
				const VkDebugUtilsMessengerCreateInfoEXT messengerInfo =
				{
					.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
					.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
						VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
					.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
					VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
					.pfnUserCallback = OnValidationMessage,
					.pUserData = &vk,
				};

				const VkResult messengerResult =
					vkCreateDebugUtilsMessengerEXT(vk.m_Instance, &messengerInfo, vk.m_AllocationCallbacks, &vk.m_Messenger);

				vk.m_IsValidationActive = messengerResult == VK_SUCCESS;

				if (vk.m_IsValidationActive)
				{
					const VkLayerProperties& layer = probe.m_ValidationProperties;
					CORE_LOG_INFO
					(
						"render: validation layer %s active (layer version %u, built for Vulkan %u.%u.%u)",
						layer.layerName,
						layer.implementationVersion,
						VK_API_VERSION_MAJOR(layer.specVersion),
						VK_API_VERSION_MINOR(layer.specVersion),
						VK_API_VERSION_PATCH(layer.specVersion)
					);
				}
			}

			if (probe.m_WantsValidation && !vk.m_IsValidationActive)
			{
				CORE_LOG_WARNING
				(
					"render: Vulkan validation requested but not active (%s)",
					probe.m_HasValidation
						? "no message callback: VK_EXT_debug_utils is missing"
						: "the layer is not installed"
				);
			}
		}

		bool HasRequiredFeatures(const FeatureChain& chain)
		{
			return chain.m_Vulkan13.dynamicRendering &&
				chain.m_Vulkan13.synchronization2 &&
				chain.m_Vulkan12.timelineSemaphore &&
				chain.m_Vulkan13.maintenance4 &&
				chain.m_Features2.features.drawIndirectFirstInstance;
		}

		// Physical device: the first discrete GPU that meets the baseline, else the first device of any other type that does.
		// Returns VK_NULL_HANDLE and accumulates every rejected device's name and reason into `rejection` when none qualifies.
		VkPhysicalDevice ChoosePhysicalDevice(VkInstance instance, VkSurfaceKHR surface, char* rejection, u32 rejectionSize)
		{
			CORE_ASSERT(instance != VK_NULL_HANDLE);

			if (rejection != nullptr && rejectionSize > 0)
			{
				rejection[0] = '\0';
			}

			u32 physicalCount = 0;
			vkEnumeratePhysicalDevices(instance, &physicalCount, nullptr);
			std::vector<VkPhysicalDevice> physicalDevices(physicalCount);
			vkEnumeratePhysicalDevices(instance, &physicalCount, physicalDevices.data());

			if (physicalDevices.empty())
			{
				WriteReason(rejection, rejectionSize, "no Vulkan device");

				return VK_NULL_HANDLE;
			}

			const auto rejectCandidate = [&](const char* deviceName, const char* candidateReason)
			{
				CORE_LOG_INFO("render: skipped Vulkan device '%s': %s", deviceName, candidateReason);
				render::vulkan::AppendPhysicalDeviceRejection(rejection, rejectionSize, deviceName, candidateReason);
			};

			// without a surface (headless) every device passes
			const auto isSurfaceSupported = [&](VkPhysicalDevice candidate, u32 graphicsQueue, const char*& surfaceRejection)
			{
				if (surface == VK_NULL_HANDLE)
				{
					return true;
				}

				return SupportsSurfacePresentation(candidate, graphicsQueue, surface, surfaceRejection);
			};

			VkPhysicalDevice chosen = VK_NULL_HANDLE;
			bool isChosenDiscrete = false;

			for (VkPhysicalDevice candidate : physicalDevices)
			{
				VkPhysicalDeviceProperties properties = {};
				vkGetPhysicalDeviceProperties(candidate, &properties);

				if (properties.apiVersion < REQUIRED_API_VERSION)
				{
					rejectCandidate(properties.deviceName, "Vulkan API version is below 1.3");
					continue;
				}

				FeatureChain chain;
				LinkFeatureChain(chain, false);
				vkGetPhysicalDeviceFeatures2(candidate, &chain.m_Features2);

				const bool hasRequiredFeatures = HasRequiredFeatures(chain);

				if (!hasRequiredFeatures)
				{
					rejectCandidate
					(
						properties.deviceName,
						"missing dynamic rendering, synchronization2, timeline semaphores, maintenance4 or drawIndirectFirstInstance"
					);

					continue;
				}

				const QueueChoice queues = ChooseQueues(candidate, surface);

				if (queues.m_Graphics == NO_QUEUE_FAMILY)
				{
					const char* queueReason =
						surface != VK_NULL_HANDLE
							? "no graphics, compute and present queue"
							: "no graphics and compute queue";
					rejectCandidate(properties.deviceName, queueReason);
					continue;
				}

				const char* surfaceRejection = nullptr;
				const bool isSurfaceUsable = isSurfaceSupported(candidate, queues.m_Graphics, surfaceRejection);

				if (!isSurfaceUsable)
				{
					rejectCandidate(properties.deviceName, surfaceRejection);
					continue;
				}

				const bool isDiscrete = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;

				if (chosen == VK_NULL_HANDLE || (isDiscrete && !isChosenDiscrete))
				{
					chosen = candidate;
					isChosenDiscrete = isDiscrete;
				}
			}

			return chosen;
		}

		// Reads the chosen device's extensions, features and subgroup/descriptor limits into support.
		void QueryDeviceSupport(VkPhysicalDevice chosen, DeviceSupport& support)
		{
			CORE_ASSERT(chosen != VK_NULL_HANDLE);

			u32 deviceExtensionCount = 0;
			vkEnumerateDeviceExtensionProperties(chosen, nullptr, &deviceExtensionCount, nullptr);

			std::vector<VkExtensionProperties> deviceExtensions(deviceExtensionCount);
			vkEnumerateDeviceExtensionProperties(chosen, nullptr, &deviceExtensionCount, deviceExtensions.data());

			support.m_HasLocalRead = HasExtension(deviceExtensions, VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME);

			LinkFeatureChain(support.m_Features, support.m_HasLocalRead);
			vkGetPhysicalDeviceFeatures2(chosen, &support.m_Features.m_Features2);
			support.m_Properties12.pNext = &support.m_Subgroup;
			VkPhysicalDeviceProperties2 properties2 =
			{
				.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
				.pNext = &support.m_Properties12,
			};

			vkGetPhysicalDeviceProperties2(chosen, &properties2);
		}

		// Tier probe: which optional tiers the chosen device (already stored in vk) supports.
		u32 ProbeTiers
		(
			const render::vulkan::VulkanDevice& vk,
			const DeviceSupport& support,
			const QueueChoice& queues,
			bool useDebugUtils
		)
		{
			CORE_ASSERT(vk.m_PhysicalDevice != VK_NULL_HANDLE);

			const VkPhysicalDeviceVulkan12Features& f12 = support.m_Features.m_Vulkan12;
			const VkPhysicalDeviceVulkan12Properties& properties12 = support.m_Properties12;
			const VkPhysicalDeviceFeatures& features = support.m_Features.m_Features2.features;
			u32 probed = render::DEVICE_TIER_ALIASING | render::DEVICE_TIER_PIPELINE_CACHE;
			// the per-stage limits too, not only the per-set ones: the layout is visible to every stage
			const render::vulkan::BindlessDescriptorLimits bindlessLimits =
			{
				.m_SetSampledImages = properties12.maxDescriptorSetUpdateAfterBindSampledImages,
				.m_SetSamplers = properties12.maxDescriptorSetUpdateAfterBindSamplers,
				.m_SetStorageBuffers = properties12.maxDescriptorSetUpdateAfterBindStorageBuffers,
				.m_StageSampledImages = properties12.maxPerStageDescriptorUpdateAfterBindSampledImages,
				.m_StageSamplers = properties12.maxPerStageDescriptorUpdateAfterBindSamplers,
				.m_StageStorageBuffers = properties12.maxPerStageDescriptorUpdateAfterBindStorageBuffers,
				.m_StageResources = properties12.maxPerStageUpdateAfterBindResources,
			};

			const bool areBindlessLimitsEnough = render::vulkan::AreBindlessLimitsSufficient(bindlessLimits);

			if (f12.descriptorIndexing &&
				f12.runtimeDescriptorArray &&
				f12.descriptorBindingPartiallyBound &&
				f12.shaderSampledImageArrayNonUniformIndexing &&
				f12.descriptorBindingSampledImageUpdateAfterBind &&
				f12.descriptorBindingStorageBufferUpdateAfterBind &&
				areBindlessLimitsEnough &&
				vk.m_Properties.limits.maxPushConstantsSize >= render::PUSH_CONSTANT_BYTES &&
				features.shaderStorageBufferArrayDynamicIndexing &&
				features.shaderSampledImageArrayDynamicIndexing &&
				features.shaderInt64)
			{
				probed |= render::DEVICE_TIER_BINDLESS;
			}

			if (f12.bufferDeviceAddress && features.shaderInt64 && (probed & render::DEVICE_TIER_BINDLESS) != 0)
			{
				probed |= render::DEVICE_TIER_BUFFER_ADDRESS;
			}

			if (f12.drawIndirectCount)
			{
				probed |= render::DEVICE_TIER_INDIRECT_COUNT;
			}

			if (support.m_HasLocalRead &&
				support.m_Features.m_LocalRead.dynamicRenderingLocalRead)
			{
				probed |= render::DEVICE_TIER_LOCAL_READ;
			}

			if (render::vulkan::HasLazilyAllocatedMemory(vk.m_MemoryProperties))
			{
				probed |= render::DEVICE_TIER_TRANSIENT;
			}

			if (queues.m_AsyncCompute != NO_QUEUE_FAMILY)
			{
				probed |= render::DEVICE_TIER_ASYNC_COMPUTE;
			}

			if (vk.m_Properties.limits.timestampComputeAndGraphics &&
				vk.m_Properties.limits.timestampPeriod > 0.0f &&
				queues.m_GraphicsTimestampBits > 0)
			{
				probed |= render::DEVICE_TIER_TIMESTAMPS;
			}

			if (useDebugUtils)
			{
				probed |= render::DEVICE_TIER_DEBUG_LABELS;
			}

			if ((support.m_Subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0 &&
				(support.m_Subgroup.supportedOperations & WAVE_OPS_SUBGROUP_OPERATIONS) == WAVE_OPS_SUBGROUP_OPERATIONS)
			{
				probed |= render::DEVICE_TIER_WAVE_OPS;
			}

			return probed;
		}

		// Active tiers: the probed ones minus the disabled ones.
		void ResolveTiers(render::Capabilities& capabilities, u32 probed, u32 disabledTiers)
		{
			capabilities.m_ProbedTiers = probed;
			capabilities.m_Tiers = probed & ~disabledTiers;

			// Buffer addresses are only read by the bindless shaders: no bindless, no addresses.
			if (!HasTier(capabilities, render::DEVICE_TIER_BINDLESS))
			{
				capabilities.m_Tiers &= ~render::DEVICE_TIER_BUFFER_ADDRESS;
			}
		}

		// Driver, device name, limits and the format flags of the capabilities.
		void FillCapabilities(render::Capabilities& capabilities, const render::vulkan::VulkanDevice& vk)
		{
			std::snprintf(capabilities.m_Driver, sizeof capabilities.m_Driver, "vulkan");
			// Cut to the capability field (the driver may report up to VK_MAX_PHYSICAL_DEVICE_NAME_SIZE bytes).
			SDL_strlcpy(capabilities.m_DeviceName, vk.m_Properties.deviceName, sizeof capabilities.m_DeviceName);
			const render::DeviceType reportedType = ToDeviceType(vk.m_Properties.deviceType);
			capabilities.m_DeviceType = render::ClassifyDeviceType(reportedType, vk.m_Properties.deviceName);

			capabilities.m_ApiVersion = vk.m_Properties.apiVersion;
			capabilities.m_TimestampPeriodNs = vk.m_Properties.limits.timestampPeriod;
			capabilities.m_MaxDrawIndirectCount = vk.m_Properties.limits.maxDrawIndirectCount;
			capabilities.m_MaxTextureSide = vk.m_Properties.limits.maxImageDimension2D;
			// The counts a colour and a depth attachment both take; the bit of a count is the count, as in SampleCount.h.
			const VkSampleCountFlags attachmentSampleCounts =
				vk.m_Properties.limits.framebufferColorSampleCounts & vk.m_Properties.limits.framebufferDepthSampleCounts;

			capabilities.m_AttachmentSampleCounts = static_cast<u32>(attachmentSampleCounts) | render::SINGLE_SAMPLE;
			capabilities.m_SupportsSpirv = true;
			capabilities.m_SupportsDxil = false;
			FillFormatCapabilities(capabilities, vk.m_PhysicalDevice);
		}

		// ------------------------------------------------------------------------------------------------ device
		void AppendPhysicalDeviceRejection(char* buffer, u32 bufferSize, const char* deviceName, const char* reason)
		{
			const bool hasBuffer = buffer != nullptr && bufferSize > 0;
			const bool hasReason = reason != nullptr && reason[0] != '\0';

			if (!hasBuffer || !hasReason)
			{
				return;
			}

			const size_t used = std::strlen(buffer);

			if (used + 1 >= bufferSize)
			{
				return;
			}

			const char* separator = used > 0 ? "; " : "";
			const size_t remaining = bufferSize - used;

			if (deviceName != nullptr && deviceName[0] != '\0')
			{
				std::snprintf(buffer + used, remaining, "%s%s: %s", separator, deviceName, reason);
			}
			else
			{
				std::snprintf(buffer + used, remaining, "%s%s", separator, reason);
			}
		}
	} // namespace vulkan
} // namespace render
