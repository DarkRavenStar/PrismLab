// Source/Render/Vulkan/VulkanBindlessLimits.h
// Whether a device's descriptor limits hold the bindless layout, as a pure function so a test can pin it without a GPU.
//
// The layout (VulkanDeviceCreate.cpp CreateBindlessHeapLayout):
//   - BINDLESS_TEXTURE_CAPACITY sampled images, as many samplers, and BINDLESS_BUFFER_CAPACITY storage buffers.
//   - All are in one update-after-bind set visible to every shader stage.
//
// Limits it needs:
//   - The per-set limits and the per-stage ones (a device can offer a large set and a small stage budget).
//   - The sum over all types of one stage (the samplers apart: they have a limit of their own).

#pragma once

#include "Core/BasicTypes.h"
#include "Render/Device.h"

namespace render::vulkan
{
	// The update-after-bind descriptor limits of VkPhysicalDeviceVulkan12Properties the bindless layout depends on.
	struct BindlessDescriptorLimits
	{
		u32 m_SetSampledImages = 0;
		u32 m_SetSamplers = 0;
		u32 m_SetStorageBuffers = 0;
		u32 m_StageSampledImages = 0;
		u32 m_StageSamplers = 0;
		u32 m_StageStorageBuffers = 0;
		u32 m_StageResources = 0; // maxPerStageUpdateAfterBindResources: all types of one stage together
	};

	constexpr bool AreBindlessLimitsSufficient(const BindlessDescriptorLimits& limits)
	{
		// Separate samplers do not count toward the stage's resources (Vulkan limits chapter: maxPerStageResources counts sampled
		// and storage images, uniform and storage buffers, input attachments), so the total is the images and the buffers.
		const u64 stageTotal = u64{ BINDLESS_TEXTURE_CAPACITY } + BINDLESS_BUFFER_CAPACITY;

		return limits.m_SetSampledImages >= BINDLESS_TEXTURE_CAPACITY &&
			limits.m_SetSamplers >= BINDLESS_TEXTURE_CAPACITY &&
			limits.m_SetStorageBuffers >= BINDLESS_BUFFER_CAPACITY &&
			limits.m_StageSampledImages >= BINDLESS_TEXTURE_CAPACITY &&
			limits.m_StageSamplers >= BINDLESS_TEXTURE_CAPACITY &&
			limits.m_StageStorageBuffers >= BINDLESS_BUFFER_CAPACITY &&
			limits.m_StageResources >= stageTotal;
	}
} // namespace render::vulkan
