// Source/Editor/VulkanCanvas.h
// Draws the GPU-driven node canvas (UI/CanvasGPU.h) on the editor's native Vulkan swapchain pass: four pipelines (grid, cards,
// pins, wires) over three persistent storage buffers per scene and frame slot, a push-constant camera, and an ImDrawList callback
// that the canvas inserts where the CPU canvas would have tessellated. Only the dirty ranges of a table are copied on a graph edit;
// panning and zooming copy nothing.

#pragma once

#include "Core/BasicTypes.h"
#include "Editor/PreRotation.h"
#include "Render/Vulkan/VulkanLoader.h"
#include "UI/CanvasGPU.h"

struct ImDrawList;
struct ImDrawCmd;

namespace editor
{
	inline constexpr u32 VULKAN_CANVAS_MAX_SCENES = 4; // canvases that draw through the GPU path at once
	inline constexpr u32 VULKAN_CANVAS_TABLE_COUNT = 3; // cards, wires, pins

	// One table's host-visible storage buffer of one frame slot.
	struct VulkanCanvasBuffer
	{
		VkBuffer m_Buffer = VK_NULL_HANDLE;
		VkDeviceMemory m_Memory = VK_NULL_HANDLE;
		void* m_Mapped = nullptr;
		VkDeviceSize m_Capacity = 0;
	};

	struct VulkanCanvasSceneSlot
	{
		VulkanCanvasBuffer m_Tables[VULKAN_CANVAS_TABLE_COUNT];
		VkDescriptorSet m_DescriptorSet = VK_NULL_HANDLE;
		u64 m_UploadedFrame = ~0ull; // frame serial of the last upload
		bool m_AreDescriptorsStale = false; // a buffer was replaced and the descriptor set was not written since
	};

	// Frames after its last use a scene's buffers are certainly idle (every slot's fence has been waited since).
	inline constexpr u64 VULKAN_CANVAS_IDLE_FRAMES = ui::CANVAS_GPU_FRAME_SLOTS + 1;

	struct VulkanCanvasScene
	{
		const ui::CanvasGPUScene* m_Scene = nullptr; // identity of the canvas
		u64 m_LastUsedFrame = 0; // frame serial of its last draw command
		VulkanCanvasSceneSlot m_Slots[ui::CANVAS_GPU_FRAME_SLOTS];
	};

	struct VulkanCanvasRenderer
	{
		VkDevice m_Device = VK_NULL_HANDLE;
		VkPhysicalDeviceMemoryProperties m_MemoryProperties = {};
		const VkAllocationCallbacks* m_AllocationCallbacks = nullptr;
		VkPipelineCache m_PipelineCache = VK_NULL_HANDLE;
		VkFormat m_ColorFormat = VK_FORMAT_UNDEFINED;
		VkDescriptorSetLayout m_SetLayout = VK_NULL_HANDLE;
		VkPipelineLayout m_PipelineLayout = VK_NULL_HANDLE;
		VkDescriptorPool m_DescriptorPool = VK_NULL_HANDLE;
		VkPipeline m_GridPipeline = VK_NULL_HANDLE;
		VkPipeline m_NodePipeline = VK_NULL_HANDLE;
		VkPipeline m_PinPipeline = VK_NULL_HANDLE;
		VkPipeline m_WirePipeline = VK_NULL_HANDLE;
		VulkanCanvasScene m_Scenes[VULKAN_CANVAS_MAX_SCENES];
		u32 m_SceneCount = 0;
		u32 m_FrameSlot = 0;
		u64 m_FrameSerial = 0;
		// The swapchain's turn this frame (VulkanPreRotation.h): the shaders turn positions and read upright pixels.
		SurfaceRotation m_Rotation = SurfaceRotation::NONE;
		// Counters of the frame being recorded (reset by BeginVulkanCanvasFrame); the last frame's values stay in m_Last*.
		u64 m_UploadBytes = 0;
		u32 m_DrawCalls = 0;
		u64 m_LastUploadBytes = 0;
		u32 m_LastDrawCalls = 0;
		bool m_IsReady = false;
	};

	// Creates the layouts, the descriptor pool and the pipelines for `colorFormat`. False (and the canvas keeps tessellating on the
	// CPU) when a shader blob or a Vulkan object is missing.
	bool InitializeVulkanCanvas
	(
		VulkanCanvasRenderer& renderer,
		VkInstance instance,
		VkPhysicalDevice physicalDevice,
		VkDevice device,
		VkPipelineCache pipelineCache,
		const VkAllocationCallbacks* allocationCallbacks,
		VkFormat colorFormat
	);

	// The device must be idle (the host waits first).
	void ShutdownVulkanCanvas(VulkanCanvasRenderer& renderer);

	// Call once per frame after the slot's fence wait and before ImGui_ImplVulkan_RenderDrawData; `rotation` is the swapchain's
	// turn (VulkanPreRotation.h).
	void BeginVulkanCanvasFrame(VulkanCanvasRenderer& renderer, u32 frameSlot, VkFormat colorFormat, SurfaceRotation rotation);

	// Closes the counters of the frame (call after the draw data was recorded).
	void EndVulkanCanvasFrame(VulkanCanvasRenderer& renderer);

	// The ImDrawCallback the canvas inserts; its user data is a ui::CanvasGPUCallbackData whose context is the renderer.
	void VulkanCanvasDrawCallback(const ImDrawList* drawList, const ImDrawCmd* command);

	// Total bytes of the three tables of one scene copied by the last upload (0 when only the camera changed).
	u64 VulkanCanvasLastUploadBytes(const VulkanCanvasRenderer& renderer);
} // namespace editor
