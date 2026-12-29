// Source/Render/Shaders/PreRotation.hlsli
// Vulkan pre-rotation in the vertex and pixel shaders of the native Vulkan editor (Source/Editor/VulkanPreRotation.h).
//
// How it works:
//   - On a turned display (an Android phone in landscape) the UI keeps its upright layout.
//   - Its vertex shaders turn each clip position into the swapchain image.
//   - Pixel shaders that work in upright pixels turn SV_Position back.
//   - quarterTurns is editor::SurfaceRotation: 0 none, 1 = 90, 2 = 180, 3 = 270 degrees clockwise.
//
// Source of the rules:
//   - They repeat editor::SwapchainClipOfDisplayClip and editor::DisplayPointOfSwapchainPoint of Source/Editor/PreRotation.h.
//   - Those are tested against the pixel rule in Source/Editor/Tests/PreRotationTests.cpp.

#ifndef PRE_ROTATION_HLSLI
#define PRE_ROTATION_HLSLI

// The clip position in the swapchain image of the upright clip position `clip`.
float2 SwapchainClipOfDisplayClip(float2 clip, uint quarterTurns)
{
	if (quarterTurns == 1u)
	{
		return float2(-clip.y, clip.x);
	}

	if (quarterTurns == 2u)
	{
		return -clip;
	}

	if (quarterTurns == 3u)
	{
		return float2(clip.y, -clip.x);
	}

	return clip;
}

// The upright point under swapchain position `position` (SV_Position.xy); `display` is the upright size in pixels.
float2 DisplayPointOfSwapchainPoint(float2 position, float2 display, uint quarterTurns)
{
	if (quarterTurns == 1u)
	{
		return float2(position.y, display.y - position.x);
	}

	if (quarterTurns == 2u)
	{
		return display - position;
	}

	if (quarterTurns == 3u)
	{
		return float2(display.x - position.y, position.x);
	}

	return position;
}

// The clip position of ImGui vertex `position` from the backend's push constants (ImGui_ImplVulkan_SetupRenderState: scale =
// 2 / DisplaySize, translate = -1 - DisplayPos * scale). On a turned display the host sets DisplaySize to the swapchain image's
// size in points (TurnImGuiDrawDataForSwapchain), so on 90 and 270 degrees the upright scale is the pushed one with x and y
// traded; DisplayPos is (0, 0) in a single-viewport app, so translate is (-1, -1) either way.
float4 ImGuiClipOfPosition(float2 position, float2 scale, float2 translate, uint quarterTurns)
{
	const bool swapsAxes = quarterTurns == 1u || quarterTurns == 3u;
	const float2 uprightScale = swapsAxes ? scale.yx : scale;
	const float2 uprightTranslate = swapsAxes ? translate.yx : translate;
	const float2 upright = position * uprightScale + uprightTranslate;

	return float4(SwapchainClipOfDisplayClip(upright, quarterTurns), 0.0, 1.0);
}

#endif
