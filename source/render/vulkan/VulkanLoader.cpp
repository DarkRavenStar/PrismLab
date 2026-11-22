// source/render/vulkan/VulkanLoader.cpp
// volk initialised from SDL's vkGetInstanceProcAddr (SDL owns the platform loader on every target, including OpenHarmony).
// Several native devices may live at once (the editor preview opens its own beside the application's): the library stays
// open while any of them does, and the pointers always come from a live instance.
#include "VulkanLoader.h"

#include "SDL3/SDL.h"
#include "SDL3/SDL_vulkan.h"

#include "core/BasicTypes.h"
#include "core/Log.h"

namespace render
{
namespace vulkan
{
namespace
{
constexpr u32 MAX_LIVE_INSTANCES = 8;

// Process-wide by nature: volk's entry points are global pointers, and so is the library SDL opened for them.
struct LoaderState
{
    u32 m_UserCount = 0;  // successful LoadGlobalFunctions calls not yet matched by UnloadFunctions
    VkInstance m_Instances[MAX_LIVE_INSTANCES] = {};
    u32 m_InstanceCount = 0;
};

LoaderState g_Loader;
}  // namespace

bool LoadGlobalFunctions()
{
    if (g_Loader.m_UserCount == 0)
    {
        if (!SDL_Vulkan_LoadLibrary(nullptr))
        {
            return false;
        }
        const PFN_vkGetInstanceProcAddr getInstanceProcAddr =
            reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
        if (getInstanceProcAddr == nullptr)
        {
            SDL_Vulkan_UnloadLibrary();
            return false;
        }
        volkInitializeCustom(getInstanceProcAddr);
        if (vkCreateInstance == nullptr)
        {
            volkFinalize();
            SDL_Vulkan_UnloadLibrary();
            return false;
        }
    }
    ++g_Loader.m_UserCount;
    return true;
}

void LoadInstanceFunctions(VkInstance instance)
{
    if (g_Loader.m_InstanceCount < MAX_LIVE_INSTANCES)
    {
        g_Loader.m_Instances[g_Loader.m_InstanceCount++] = instance;
    }
    else
    {
        CORE_LOG_WARNING("render: more than %u Vulkan instances at once", MAX_LIVE_INSTANCES);
    }
    volkLoadInstance(instance);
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
        SDL_Vulkan_UnloadLibrary();
        g_Loader.m_InstanceCount = 0;
    }
}
}  // namespace vulkan
}  // namespace render
