// Source/Editor/RendererChoice.h
// How the editor window draws.
//
// Native Vulkan:
//   - A window draws with it by default ("auto", or no --renderer on a window that is not headless).
//   - It may be unable to start on the device (no Vulkan 1.3, no suitable GPU).
//   - Then the editor starts again on an SDL renderer (EditorHost.cpp).
//   - A named "vulkan-native" never falls back, so a test that asks for it fails instead.
//
// The SDL renderer:
//   - --renderer wins.
//   - A headless run draws with "software" (no GPU needed).
//   - A window on a platform where the GPU renderer is the default (Android) asks for "gpu".
//   - Why: the canvas text is crisp MSDF, the panels' pictures need no readback, a phone's CPU is not spent drawing the UI.
//
// Defaults elsewhere:
//   - Elsewhere SDL picks its own default.
//   - The host falls back to SDL's default when a default "gpu" cannot be created.

#pragma once

#include <cstring>

namespace editor
{
	inline constexpr const char* GPU_RENDERER_NAME = "gpu";
	inline constexpr const char* SOFTWARE_RENDERER_NAME = "software";
	inline constexpr const char* NATIVE_VULKAN_RENDERER_NAME = "vulkan-native";

	// native Vulkan with the SDL fallback, the default of a window (useful to name for a headless or screenshot run)
	inline constexpr const char* AUTO_RENDERER_NAME = "auto";

	inline bool IsNativeVulkanRenderer(const char* requested)
	{
		if (requested == nullptr)
		{
			return false;
		}

		const bool isNativeName = std::strcmp(requested, NATIVE_VULKAN_RENDERER_NAME) == 0;

		return isNativeName;
	}

	inline bool IsAutoRenderer(const char* requested)
	{
		if (requested == nullptr)
		{
			return false;
		}

		const bool isAutoName = std::strcmp(requested, AUTO_RENDERER_NAME) == 0;

		return isAutoName;
	}

	// True when the run starts on native Vulkan: named, or by default ("auto", or no renderer on a window that is not
	// headless) unless native Vulkan has already failed to start on this device (`isNativeRefused`).
	inline bool ShouldTryNativeVulkan(const char* requested, bool isHeadless, bool isNativeRefused)
	{
		if (IsNativeVulkanRenderer(requested))
		{
			return true;
		}

		if (isNativeRefused)
		{
			return false;
		}

		const bool isAuto = IsAutoRenderer(requested);
		const bool isUnnamedWindow = requested == nullptr && !isHeadless;

		return isAuto || isUnnamedWindow;
	}

	// True when a failed native Vulkan start may go on with an SDL renderer: only when native Vulkan was not named.
	inline bool MayFallBackFromNativeVulkan(const char* requested)
	{
		return !IsNativeVulkanRenderer(requested);
	}

#ifdef __ANDROID__
	inline constexpr bool IS_GPU_RENDERER_DEFAULT = true;
#else
	inline constexpr bool IS_GPU_RENDERER_DEFAULT = false;
#endif

	// The SDL renderer of a run that does not draw with native Vulkan; nullptr = SDL's default renderer. "auto" counts as no
	// name: it already tried native Vulkan.
	inline const char* PickRendererName(const char* requested, bool isHeadless, bool isGpuDefault)
	{
		if (requested != nullptr)
		{
			const bool isAutoName = std::strcmp(requested, AUTO_RENDERER_NAME) == 0;

			if (!isAutoName)
			{
				return requested;
			}
		}

		if (isHeadless)
		{
			return SOFTWARE_RENDERER_NAME;
		}

		return isGpuDefault ? GPU_RENDERER_NAME : nullptr;
	}
} // namespace editor
