// Source/Render/Vulkan/VulkanLoader.cpp
// volk initialised from SDL's vkGetInstanceProcAddr or a directly opened driver.
// Several native devices may live at once (the editor preview opens its own beside the application's): the library stays
// open while any of them does, and the pointers always come from a live instance.

#include "VulkanLoader.h"

#include <string>

#include "SDL3/SDL.h"
#include "SDL3/SDL_vulkan.h"

#include "Core/BasicTypes.h"
#include "Core/Log.h"

namespace
{
	constexpr u32 MAX_LIVE_INSTANCES = 8;

	// Process-wide by nature: volk's entry points are global pointers, and so is the library SDL opened for them.
	struct LoaderState
	{
		// successful LoadGlobalFunctions calls not yet matched by UnloadFunctions
		u32 m_UserCount = 0;
		std::string m_DirectDriver;
		SDL_SharedObject* m_Library = nullptr;
		bool m_UsesDirectDriver = false;
		VkInstance m_Instances[MAX_LIVE_INSTANCES] = {};
		u32 m_InstanceCount = 0;
	};

	LoaderState g_Loader;

	// Opens the driver library: the named one directly, or SDL's own.
	bool OpenLibrary(bool direct)
	{
		if (!direct)
		{
			return SDL_Vulkan_LoadLibrary(nullptr);
		}

		g_Loader.m_Library = SDL_LoadObject(g_Loader.m_DirectDriver.c_str());

		return g_Loader.m_Library != nullptr;
	}

	void CloseLibrary(bool direct)
	{
		if (direct)
		{
			SDL_UnloadObject(g_Loader.m_Library);
		}
		else
		{
			SDL_Vulkan_UnloadLibrary();
		}

		g_Loader.m_Library = nullptr;
	}

	// The first user opens the library and initialises volk; false leaves everything closed.
	bool InitializeFirstUser()
	{
		const bool direct = !g_Loader.m_DirectDriver.empty();

		if (!OpenLibrary(direct))
		{
			return false;
		}

		g_Loader.m_UsesDirectDriver = direct;
		// The plain entry point: SwiftShader refuses Vulkan above 1.0 through vk_icd* without the loader's version handshake.
		SDL_FunctionPointer getInstanceProcAddrSymbol =
			direct ? SDL_LoadFunction(g_Loader.m_Library, "vkGetInstanceProcAddr") : SDL_Vulkan_GetVkGetInstanceProcAddr();

		const PFN_vkGetInstanceProcAddr getInstanceProcAddr =
			reinterpret_cast<PFN_vkGetInstanceProcAddr>(getInstanceProcAddrSymbol);

		if (getInstanceProcAddr == nullptr)
		{
			CloseLibrary(direct);

			return false;
		}

		volkInitializeCustom(getInstanceProcAddr);

		if (vkCreateInstance == nullptr)
		{
			volkFinalize();
			CloseLibrary(direct);

			return false;
		}

		return true;
	}
} // namespace

namespace render
{
	namespace vulkan
	{
		void SetDirectDriver(const char* libraryName)
		{
			if (g_Loader.m_UserCount != 0)
			{
				return;
			}

			g_Loader.m_DirectDriver = libraryName ? libraryName : "";
		}

		bool LoadGlobalFunctions()
		{
			if (g_Loader.m_UserCount != 0)
			{
				++g_Loader.m_UserCount;

				return true;
			}

			const bool isInitialized = InitializeFirstUser();

			if (!isInitialized)
			{
				return false;
			}

			++g_Loader.m_UserCount;

			return true;
		}

		bool LoadInstanceFunctions(VkInstance instance)
		{
			if (g_Loader.m_InstanceCount == MAX_LIVE_INSTANCES)
			{
				CORE_LOG_WARNING("render: Vulkan instance limit of %u reached", MAX_LIVE_INSTANCES);

				return false;
			}

			g_Loader.m_Instances[g_Loader.m_InstanceCount++] = instance;
			volkLoadInstance(instance);

			return true;
		}

		void ForgetInstance(VkInstance instance)
		{
			for (u32 i = 0; i < g_Loader.m_InstanceCount; ++i)
			{
				if (g_Loader.m_Instances[i] == instance)
				{
					g_Loader.m_Instances[i] = g_Loader.m_Instances[--g_Loader.m_InstanceCount];
					break;
				}
			}

			// The pointers may have come from the instance about to be destroyed: reload them from one that lives on.
			if (g_Loader.m_InstanceCount > 0)
			{
				volkLoadInstance(g_Loader.m_Instances[g_Loader.m_InstanceCount - 1]);
			}
		}

		void UnloadFunctions()
		{
			if (g_Loader.m_UserCount == 0)
			{
				return;
			}

			--g_Loader.m_UserCount;

			if (g_Loader.m_UserCount == 0)
			{
				volkFinalize();

				if (g_Loader.m_UsesDirectDriver)
				{
					SDL_UnloadObject(g_Loader.m_Library);
					g_Loader.m_Library = nullptr;
					g_Loader.m_UsesDirectDriver = false;
				}
				else
				{
					SDL_Vulkan_UnloadLibrary();
				}

				g_Loader.m_InstanceCount = 0;
			}
		}
	} // namespace vulkan
} // namespace render
