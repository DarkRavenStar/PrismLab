// Source/Editor/RendererChoice.h
// Which SDL renderer the editor window asks for. --renderer wins; a headless run draws with "software" (no GPU needed); a
// window on a platform where the GPU renderer is the default (Android) asks for "gpu": the canvas text is crisp MSDF, the
// panels' pictures need no readback, and a phone's CPU is not spent drawing the UI. Elsewhere SDL picks its own default.
// The host falls back to SDL's default when a default "gpu" cannot be created.

#pragma once

#include <cstring>

namespace editor
{
	inline constexpr const char* GPU_RENDERER_NAME = "gpu";
	inline constexpr const char* SOFTWARE_RENDERER_NAME = "software";
	inline constexpr const char* NATIVE_VULKAN_RENDERER_NAME = "vulkan-native";

	inline bool IsNativeVulkanRenderer(const char* requested)
	{
		return requested != nullptr && std::strcmp(requested, NATIVE_VULKAN_RENDERER_NAME) == 0;
	}

#ifdef __ANDROID__
	inline constexpr bool IS_GPU_RENDERER_DEFAULT = true;
#else
	inline constexpr bool IS_GPU_RENDERER_DEFAULT = false;
#endif

	// nullptr = SDL's default renderer.
	constexpr const char* PickRendererName(
		const char* requested,
		bool isHeadless,
		bool isGpuDefault
	)
	{
		if (requested != nullptr)
		{
			return requested;
		}

		if (isHeadless)
		{
			return SOFTWARE_RENDERER_NAME;
		}

		return isGpuDefault ? GPU_RENDERER_NAME : nullptr;
	}
} // namespace editor
