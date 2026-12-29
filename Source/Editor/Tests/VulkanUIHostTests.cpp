// Source/Editor/Tests/VulkanUIHostTests.cpp
// The native Vulkan UI host (VulkanUIHost.cpp) on a turned display, and the time it reports as spent waiting.
//
// How it works:
//   - The display case is the swapchain being made again.
//   - No GPU: the Vulkan entry points the host uses (volk's global pointers) are replaced by functions.
//     They count handles and answer from g_Surface.
//   - The window is SDL's "dummy" video driver.
//
// Exit code 0 passed, 1 failed, 77 skipped (no compiled editor shaders beside the executable).

#include <cstdint>
#include <cstdio>
#include <vector>

#include "SDL3/SDL.h"
#include "doctest/doctest.h"

#include "Core/BasicTypes.h"
#include "Editor/VulkanUIHost.h"
#include "Render/Renderer.h"
#include "Render/ShaderBlobs.h"
#include "Test/TestSkip.h"

namespace
{
	constexpr int WINDOW_WIDTH = 640;
	constexpr int WINDOW_HEIGHT = 400;
	constexpr u32 SWAPCHAIN_IMAGE_COUNT = 3;
	constexpr u32 LARGEST_IMAGE_SIDE = 4096;
	constexpr std::size_t PATH_CAPACITY = 1024;
	constexpr float CLEAR_COLOR[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

	// What the pretended surface answers next.
	struct SurfaceState
	{
		VkSurfaceTransformFlagBitsKHR m_Transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
		VkResult m_SwapchainResult = VK_SUCCESS;
		// How long the GPU takes to finish the earlier frame, and the display to give an image back.
		u32 m_FenceMilliseconds = 0;
		u32 m_AcquireMilliseconds = 0;
	};

	SurfaceState g_Surface;

	// The turns the host reported to the owner of the text pipeline.
	std::vector<editor::SurfaceRotation> g_ReportedRotations;

	// A handle that is never read: each one a different small number.
	template <typename Handle>
	Handle MakeHandle()
	{
		static std::uintptr_t s_LastHandle = 0;
		++s_LastHandle;

		return (Handle)s_LastHandle; // a pointer on 64-bit targets, a plain u64 on 32-bit ones
	}

	void NoteSwapchainChanged(void* context, VkFormat format, editor::SurfaceRotation rotation)
	{
		MARK_UNUSED(context);
		MARK_UNUSED(format);
		g_ReportedRotations.push_back(rotation);
	}

	// Every entry point CreateOrRecreateSwapchain calls. The acquire reports an outdated swapchain, so no frame is recorded.
	void InstallPretendedVulkan()
	{
		vkDeviceWaitIdle = [](VkDevice) -> VkResult
		{
			return VK_SUCCESS;
		};

		vkWaitForFences = [](VkDevice, u32, const VkFence*, VkBool32, u64) -> VkResult
		{
			SDL_Delay(g_Surface.m_FenceMilliseconds);

			return VK_SUCCESS;
		};

		vkGetPhysicalDeviceSurfaceCapabilitiesKHR = [](VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR* capabilities)
		{
			*capabilities = VkSurfaceCapabilitiesKHR{};
			capabilities->minImageCount = 2;
			capabilities->currentExtent = { static_cast<u32>(WINDOW_WIDTH), static_cast<u32>(WINDOW_HEIGHT) };
			capabilities->minImageExtent = { 1, 1 };
			capabilities->maxImageExtent = { LARGEST_IMAGE_SIDE, LARGEST_IMAGE_SIDE };
			capabilities->maxImageArrayLayers = 1;
			capabilities->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR;
			capabilities->currentTransform = g_Surface.m_Transform;
			capabilities->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
			capabilities->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

			return VK_SUCCESS;
		};

		vkGetPhysicalDeviceSurfaceFormatsKHR = [](VkPhysicalDevice, VkSurfaceKHR, u32* count, VkSurfaceFormatKHR* formats)
		{
			*count = 1;

			if (formats != nullptr)
			{
				formats[0] = { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
			}

			return VK_SUCCESS;
		};

		vkCreateSwapchainKHR =
			[](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR* swapchain) -> VkResult
		{
			*swapchain = g_Surface.m_SwapchainResult == VK_SUCCESS ? MakeHandle<VkSwapchainKHR>() : VK_NULL_HANDLE;

			return g_Surface.m_SwapchainResult;
		};

		vkGetSwapchainImagesKHR = [](VkDevice, VkSwapchainKHR, u32* count, VkImage* images) -> VkResult
		{
			*count = SWAPCHAIN_IMAGE_COUNT;

			for (u32 i = 0; images != nullptr && i < SWAPCHAIN_IMAGE_COUNT; ++i)
			{
				images[i] = MakeHandle<VkImage>();
			}

			return VK_SUCCESS;
		};

		vkAcquireNextImageKHR = [](VkDevice, VkSwapchainKHR, u64, VkSemaphore, VkFence, u32*) -> VkResult
		{
			SDL_Delay(g_Surface.m_AcquireMilliseconds);

			return VK_ERROR_OUT_OF_DATE_KHR;
		};

		vkCreateImageView = [](VkDevice, const VkImageViewCreateInfo*, const VkAllocationCallbacks*, VkImageView* view)
		{
			*view = MakeHandle<VkImageView>();

			return VK_SUCCESS;
		};

		vkCreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* semaphore)
		{
			*semaphore = MakeHandle<VkSemaphore>();

			return VK_SUCCESS;
		};

		vkCreateDescriptorSetLayout =
			[](VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*, VkDescriptorSetLayout* layout)
		{
			*layout = MakeHandle<VkDescriptorSetLayout>();

			return VK_SUCCESS;
		};

		vkCreatePipelineLayout =
			[](VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*, VkPipelineLayout* layout) -> VkResult
		{
			*layout = MakeHandle<VkPipelineLayout>();

			return VK_SUCCESS;
		};

		vkCreateShaderModule =
			[](VkDevice, const VkShaderModuleCreateInfo*, const VkAllocationCallbacks*, VkShaderModule* module) -> VkResult
		{
			*module = MakeHandle<VkShaderModule>();

			return VK_SUCCESS;
		};

		vkCreateGraphicsPipelines = [](VkDevice, VkPipelineCache, u32, const auto*, const auto*, VkPipeline* pipeline)
		{
			*pipeline = MakeHandle<VkPipeline>();

			return VK_SUCCESS;
		};

		vkDestroySwapchainKHR = [](VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*)
		{
		};

		vkDestroyImageView = [](VkDevice, VkImageView, const VkAllocationCallbacks*)
		{
		};

		vkDestroySemaphore = [](VkDevice, VkSemaphore, const VkAllocationCallbacks*)
		{
		};

		vkDestroyDescriptorSetLayout = [](VkDevice, VkDescriptorSetLayout, const VkAllocationCallbacks*)
		{
		};

		vkDestroyPipelineLayout = [](VkDevice, VkPipelineLayout, const VkAllocationCallbacks*)
		{
		};

		vkDestroyShaderModule = [](VkDevice, VkShaderModule, const VkAllocationCallbacks*)
		{
		};

		vkDestroyPipeline = [](VkDevice, VkPipeline, const VkAllocationCallbacks*)
		{
		};
	}

	// The turned UI pipeline reads its shader from beside the executable.
	bool HasTurnedUIShader()
	{
		char directory[PATH_CAPACITY];
		render::DefaultShaderDirectory(directory, sizeof directory);
		std::vector<u8> code;

		return render::ReadShaderBlob(directory, "PreRotation.VSImGuiTurned.spv", code);
	}

	// A host that is ready to draw into a hidden window through the pretended entry points.
	struct PretendedHost
	{
		PretendedHost()
		{
			SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
			REQUIRE(SDL_Init(SDL_INIT_VIDEO));
			m_Window = SDL_CreateWindow("vulkan ui host", WINDOW_WIDTH, WINDOW_HEIGHT, SDL_WINDOW_HIDDEN);
			REQUIRE(m_Window != nullptr);
			InstallPretendedVulkan();
			m_Host.m_Window = m_Window;
			m_Host.m_Handles.m_Device = MakeHandle<VkDevice>();
			m_Host.m_Handles.m_PhysicalDevice = MakeHandle<VkPhysicalDevice>();
			m_Host.m_Handles.m_Surface = MakeHandle<VkSurfaceKHR>();
			m_Host.m_IsReady = true;
		}

		~PretendedHost()
		{
			SDL_DestroyWindow(m_Window);
			SDL_Quit();
		}

		PretendedHost(const PretendedHost&) = delete;
		PretendedHost& operator=(const PretendedHost&) = delete;

		SDL_Window* m_Window = nullptr;
		editor::VulkanUIHost m_Host;
	};

	// One frame on a surface turned by `transform`; the swapchain is made again with `swapchainResult`.
	void RemakeSwapchain(editor::VulkanUIHost& host, VkSurfaceTransformFlagBitsKHR transform, VkResult swapchainResult)
	{
		g_Surface =
		{
			.m_Transform = transform,
			.m_SwapchainResult = swapchainResult,
		};

		editor::MarkVulkanSwapchainDirty(host);
		CHECK_FALSE(editor::RenderVulkanUIFrame(host, CLEAR_COLOR)); // no image is ever acquired
	}
} // namespace

// A tablet held the other way up (180 degrees) loses its swapchain, as on every trip to the background, and comes back
// upright: the text pipeline has the old turn built in, so its owner must hear of the new one.
TEST_CASE("VulkanUIHostReportsATurnThatHappenedWhileThereWasNoSwapchain")
{
	if (!HasTurnedUIShader())
	{
		std::printf("SKIP: no compiled editor shaders (build prismlab_render_shaders)\n");
		engine::test::MarkTestSkipped();

		return;
	}

	PretendedHost pretended;
	editor::VulkanUIHost& host = pretended.m_Host;

	// as InitializeVulkanUIHost: the first swapchain comes before ImGui's backend and the text pipeline
	RemakeSwapchain(host, VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR, VK_SUCCESS);
	CHECK(host.m_PreRotation.m_Rotation == editor::SurfaceRotation::CLOCKWISE_180);
	host.m_IsImGuiVulkanInitialized = true;
	host.m_SwapchainChanged = NoteSwapchainChanged;
	g_ReportedRotations.clear();

	RemakeSwapchain(host, VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR, VK_ERROR_OUT_OF_HOST_MEMORY);
	CHECK(host.m_Swapchain == VK_NULL_HANDLE);
	CHECK(g_ReportedRotations.empty());

	RemakeSwapchain(host, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, VK_SUCCESS);
	CHECK(host.m_PreRotation.m_Rotation == editor::SurfaceRotation::NONE);
	REQUIRE(g_ReportedRotations.size() == 1);
	CHECK(g_ReportedRotations[0] == editor::SurfaceRotation::NONE);

	// the same turn again is no change
	RemakeSwapchain(host, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, VK_SUCCESS);
	CHECK(g_ReportedRotations.size() == 1);

	RemakeSwapchain(host, VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR, VK_SUCCESS);
	REQUIRE(g_ReportedRotations.size() == 2);
	CHECK(g_ReportedRotations[1] == editor::SurfaceRotation::CLOCKWISE_180);
}

// The Performance panel shows the CPU work of a frame. A frame that waits for the GPU or for the display is no slower on the CPU.
TEST_CASE("VulkanUIHostReportsHowLongAFrameWaited")
{
	constexpr u32 FENCE_WAIT = 20;
	constexpr u32 ACQUIRE_WAIT = 30;
	constexpr f32 LONGEST_WORK = 10.0f; // milliseconds; far more than the pretended calls take
	PretendedHost pretended;
	editor::VulkanUIHost& host = pretended.m_Host;
	g_Surface = {};
	MARK_UNUSED(editor::RenderVulkanUIFrame(host, CLEAR_COLOR)); // makes the swapchain
	CHECK(host.m_WaitMilliseconds < LONGEST_WORK);

	g_Surface.m_FenceMilliseconds = FENCE_WAIT;
	g_Surface.m_AcquireMilliseconds = ACQUIRE_WAIT;
	const u64 start = SDL_GetTicksNS();
	MARK_UNUSED(editor::RenderVulkanUIFrame(host, CLEAR_COLOR));
	const f32 frameMilliseconds = static_cast<f32>(SDL_GetTicksNS() - start) / static_cast<f32>(SDL_NS_PER_MS);
	g_Surface = {};
	CHECK(host.m_WaitMilliseconds >= static_cast<f32>(FENCE_WAIT + ACQUIRE_WAIT));
	CHECK(host.m_WaitMilliseconds <= frameMilliseconds);
	CHECK(editor::CPUWorkMilliseconds(frameMilliseconds, host.m_WaitMilliseconds) < LONGEST_WORK);

	// two clocks: a wait that looks longer than its frame is no negative work
	CHECK(editor::CPUWorkMilliseconds(1.0f, 1.5f) == 0.0f);
}
