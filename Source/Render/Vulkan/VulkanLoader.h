// Source/Render/Vulkan/VulkanLoader.h
// Vulkan entry points through volk (ThirdParty/volk).
//
// Loading:
//   - They are global pointers loaded at run time, so nothing links against a Vulkan library.
//   - The first pointer comes from SDL (SDL_Vulkan_GetVkGetInstanceProcAddr), which opens the platform's loader.
//   - That loader is vulkan-1.dll, libvulkan.so, or the Android and OpenHarmony/HarmonyOS system loaders.
//
// Device-level functions:
//   - They go through the loader's dispatch (volkLoadInstance), not volkLoadDevice.
//   - Several native devices may live in one process (the editor preview opens its own).
//   - A pointer loaded from one device is only valid for that device.

#pragma once

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include "volk.h"

// Single-thread use: every function below changes the process-wide loader state and volk's global pointers without a
// lock, so devices are created and destroyed from one thread at a time. At most 8 devices live at once
// (MAX_LIVE_INSTANCES in VulkanLoader.cpp): LoadInstanceFunctions refuses the next one and logs a warning.
namespace render
{
	namespace vulkan
	{
		// Opens the Vulkan library through SDL or the direct driver (first user) and loads the global entry points. False when
		// the library cannot be opened or has no usable entry points; the step that failed is logged with SDL's error.
		// Every true return is matched by one UnloadFunctions.
		bool LoadGlobalFunctions();

		// Selects a direct driver for the next load; null or empty selects the SDL loader. Ignored while loaded.
		void SetDirectDriver(const char* libraryName);

		// Loads and remembers `instance`; false when the live instance table is full.
		bool LoadInstanceFunctions(VkInstance instance);

		// Before vkDestroyInstance: the pointers are reloaded from another live instance, if there is one.
		void ForgetInstance(VkInstance instance);

		// The last user clears every pointer and closes the library.
		void UnloadFunctions();
	} // namespace vulkan
} // namespace render
