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

	// Opens the driver library: the named one directly, or SDL's own. A failure is logged with the call that failed and SDL's
	// error.
	bool OpenLibrary(bool direct)
	{
		if (!direct)
		{
			const bool isLoaded = SDL_Vulkan_LoadLibrary(nullptr);

			if (!isLoaded)
			{
				CORE_LOG_WARNING("render: SDL_Vulkan_LoadLibrary could not open the Vulkan loader: %s", SDL_GetError());
			}

			return isLoaded;
		}

		g_Loader.m_Library = SDL_LoadObject(g_Loader.m_DirectDriver.c_str());

		if (g_Loader.m_Library == nullptr)
		{
			CORE_LOG_WARNING
			(
				"render: SDL_LoadObject could not open the Vulkan driver %s: %s",
				g_Loader.m_DirectDriver.c_str(),
				SDL_GetError()
			);

			return false;
		}

		return true;
	}

	// The library's vkGetInstanceProcAddr, the one entry point volk starts from; nullptr (logged) when it has none.
	PFN_vkGetInstanceProcAddr FindGetInstanceProcAddr(bool direct)
	{
		// The plain entry point: SwiftShader refuses Vulkan above 1.0 through vk_icd* without the loader's version handshake.
		SDL_FunctionPointer symbol =
			direct ? SDL_LoadFunction(g_Loader.m_Library, "vkGetInstanceProcAddr") : SDL_Vulkan_GetVkGetInstanceProcAddr();

		if (symbol == nullptr)
		{
			const char* const call = direct ? "SDL_LoadFunction" : "SDL_Vulkan_GetVkGetInstanceProcAddr";
			const char* const library = direct ? g_Loader.m_DirectDriver.c_str() : "the Vulkan loader";
			CORE_LOG_WARNING("render: %s found no vkGetInstanceProcAddr in %s: %s", call, library, SDL_GetError());
		}

		return reinterpret_cast<PFN_vkGetInstanceProcAddr>(symbol);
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

	// The first user opens the library and initialises volk; false (each step logs what failed) leaves everything closed.
	bool InitializeFirstUser()
	{
		const bool direct = !g_Loader.m_DirectDriver.empty();
		// an error an earlier SDL call left must not be reported as the reason of this load
		SDL_ClearError();

		if (!OpenLibrary(direct))
		{
			return false;
		}

		g_Loader.m_UsesDirectDriver = direct;
		const PFN_vkGetInstanceProcAddr getInstanceProcAddr = FindGetInstanceProcAddr(direct);

		if (getInstanceProcAddr == nullptr)
		{
			CloseLibrary(direct);

			return false;
		}

		volkInitializeCustom(getInstanceProcAddr);

		if (vkCreateInstance == nullptr)
		{
			CORE_LOG_WARNING("render: vkGetInstanceProcAddr of the Vulkan library returned no vkCreateInstance");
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
