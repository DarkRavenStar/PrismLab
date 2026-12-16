// Source/Render/Vulkan/VulkanLoader.h
// Vulkan entry points through volk (ThirdParty/volk): global pointers loaded at run time, so nothing
// links against a Vulkan library. The first pointer comes from SDL (SDL_Vulkan_GetVkGetInstanceProcAddr), which opens the
// platform's loader (vulkan-1.dll, libvulkan.so, the Android and OpenHarmony system loaders).
// Device-level functions go through the loader's dispatch (volkLoadInstance), not volkLoadDevice: several native devices may
// live in one process (the editor preview opens its own), and a pointer loaded from one device is only valid for that device.

#pragma once

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include "volk.h"

namespace render
{
	namespace vulkan
	{
		// Opens the Vulkan library through SDL (first user) and loads the global entry points. False when there is no Vulkan loader.
		// Every true return is matched by one UnloadFunctions.
		bool LoadGlobalFunctions();

		// Selects a direct driver for the next load; null or empty selects the SDL loader. Ignored while loaded.
		void SetDirectDriver(const char* libraryName);

		// Loads the instance- and device-level entry points from `instance` and remembers it as live.
		void LoadInstanceFunctions(VkInstance instance);

		// Before vkDestroyInstance: the pointers are reloaded from another live instance, if there is one.
		void ForgetInstance(VkInstance instance);

		// The last user clears every pointer and closes the library.
		void UnloadFunctions();
	} // namespace vulkan
} // namespace render
