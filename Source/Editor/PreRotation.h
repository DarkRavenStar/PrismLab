// Source/Editor/PreRotation.h
// The quarter turn a phone's display expects the app to apply before it presents (Vulkan pre-rotation), as integer maths.
//
// Why:
//   - A phone panel has one native orientation (portrait on most phones).
//   - When the app runs in landscape, Android reports the surface transform VK_SURFACE_TRANSFORM_ROTATE_90.
//   - On the other landscape side it is 270.
//
// How it works:
//   - In landscape the swapchain keeps the native size (1080x2340); its preTransform says the content is already turned.
//   - The display then shows it without a composition pass of its own.
//   - The editor lays its UI out at the size the window has (2340x1080).
//
// What gets turned:
//   - The editor's vertex shaders turn every position into the swapchain image.
//   - The scissor rectangles are turned on the CPU (VulkanPreRotation.h), so no extra pass or picture is needed.
//   - Desktop surfaces report no rotation and draw unchanged.
//
// Sources:
//   - Android "Handle device orientation with Vulkan pre-rotation".
//   - https://developer.android.com/games/optimize/vulkan-prerotation
//   - It says: rotate in the vertex shader, turn viewport and scissor.
//   - The Vulkan specification of VkSurfaceTransformFlagBitsKHR ("image content is rotated 90 degrees clockwise").
//
// Host-free: no Vulkan, no SDL.
// Source/Render/Shaders/PreRotation.hlsli repeats SwapchainClipOfDisplayClip and DisplayPointOfSwapchainPoint.
// Tests: Source/Editor/Tests/PreRotationTests.cpp.

#pragma once

#include "Core/BasicTypes.h"
#include "Core/Math.h"

namespace editor
{
	inline constexpr u32 DEGREES_PER_QUARTER_TURN = 90;

	// Clockwise quarter turns of the content, as VkSurfaceTransformFlagBitsKHR names them.
	enum class SurfaceRotation : u8
	{
		NONE,
		CLOCKWISE_90,
		CLOCKWISE_180,
		CLOCKWISE_270,
	};

	struct PixelSize
	{
		u32 m_Width = 0;
		u32 m_Height = 0;
	};

	struct Pixel
	{
		u32 x = 0;
		u32 y = 0;
	};

	// The VkSurfaceTransformFlagBitsKHR values this file chooses between, repeated so the choice stays host-free
	// (VulkanPreRotation.cpp asserts they equal Vulkan's).
	inline constexpr u32 SURFACE_TRANSFORM_IDENTITY = 0x1;
	inline constexpr u32 SURFACE_TRANSFORM_ROTATE_90 = 0x2;
	inline constexpr u32 SURFACE_TRANSFORM_ROTATE_180 = 0x4;
	inline constexpr u32 SURFACE_TRANSFORM_ROTATE_270 = 0x8;

	// The swapchain's preTransform and the turn the UI draws with; they always describe the same content.
	struct PreTransformChoice
	{
		u32 m_Transform = SURFACE_TRANSFORM_IDENTITY;
		SurfaceRotation m_Rotation = SurfaceRotation::NONE;
		bool m_IsMatched = true; // false: no supported transform matches what the UI draws (logged by the caller)
	};

	// An axis-aligned rectangle in a continuous plane (points or pixels): min corner, max corner.
	struct PlaneRect
	{
		core::Vec2 m_Min;
		core::Vec2 m_Max;
	};

	// True when the swapchain image is turned against the window and the UI draws turned.
	constexpr bool NeedsPreRotation(SurfaceRotation rotation)
	{
		return rotation != SurfaceRotation::NONE;
	}

	// True for 90 and 270: width and height trade places between the window and the swapchain image.
	constexpr bool SwapsAxes(SurfaceRotation rotation)
	{
		return rotation == SurfaceRotation::CLOCKWISE_90 || rotation == SurfaceRotation::CLOCKWISE_270;
	}

	// The swapchain image size (native orientation) for a window of `display` pixels.
	constexpr PixelSize SwapchainSizeOfDisplay(PixelSize display, SurfaceRotation rotation)
	{
		if (SwapsAxes(rotation))
		{
			return
			{
				.m_Width = display.m_Height,
				.m_Height = display.m_Width,
			};
		}

		return display;
	}

	// The preTransform for a surface whose currentTransform is `current` and whose supportedTransforms are `supported`.
	// Identity and the three quarter turns are drawn by the UI itself (pre-rotation). Any other transform (the mirrored ones,
	// which no phone reports today) is left to the compositor with an identity preTransform, so the declared transform never
	// differs from what is drawn; only when identity is not supported either is the mismatch kept and reported.
	constexpr PreTransformChoice ChoosePreTransform(u32 current, u32 supported)
	{
		switch (current)
		{
			case SURFACE_TRANSFORM_IDENTITY: return { .m_Transform = current, .m_Rotation = SurfaceRotation::NONE };

			case SURFACE_TRANSFORM_ROTATE_90: return { .m_Transform = current, .m_Rotation = SurfaceRotation::CLOCKWISE_90 };

			case SURFACE_TRANSFORM_ROTATE_180: return { .m_Transform = current, .m_Rotation = SurfaceRotation::CLOCKWISE_180 };

			case SURFACE_TRANSFORM_ROTATE_270: return { .m_Transform = current, .m_Rotation = SurfaceRotation::CLOCKWISE_270 };

			default: break;
		}

		if ((supported & SURFACE_TRANSFORM_IDENTITY) != 0)
		{
			return { .m_Transform = SURFACE_TRANSFORM_IDENTITY, .m_Rotation = SurfaceRotation::NONE };
		}

		return
		{
			.m_Transform = current,
			.m_Rotation = SurfaceRotation::NONE,
			.m_IsMatched = false,
		};
	}

	constexpr u32 ClampSide(u32 value, u32 low, u32 high)
	{
		if (value < low)
		{
			return low;
		}

		return value > high ? high : value;
	}

	// `size` with each side clamped to the surface's [minImageExtent, maxImageExtent]; a swapchain outside it is invalid.
	constexpr PixelSize ClampPixelSize(PixelSize size, PixelSize minimum, PixelSize maximum)
	{
		return
		{
			.m_Width = ClampSide(size.m_Width, minimum.m_Width, maximum.m_Width),
			.m_Height = ClampSide(size.m_Height, minimum.m_Height, maximum.m_Height),
		};
	}

	// The UI's size and the swapchain image's size on a turned display.
	struct TurnedSizes
	{
		PixelSize m_Display;
		PixelSize m_Swapchain;
	};

	// The sizes for a window of `window` pixels turned by `rotation`.
	//
	// Sizes:
	//   - The swapchain takes the window's size with the axes traded, clamped to the surface's image extent range.
	//   - The range is `minimum`, `maximum`, as the surface reports them, native orientation.
	//   - The UI takes the clamped size traded back, so the two always describe the same picture.
	//
	// Why the window is the source:
	//   - Android's currentExtent follows the current orientation on some devices (for example 2340x1080 in landscape).
	//   - On others it follows the native one.
	constexpr TurnedSizes TurnedSwapchainSizes(PixelSize window, PixelSize minimum, PixelSize maximum, SurfaceRotation rotation)
	{
		const PixelSize swapchain = ClampPixelSize(SwapchainSizeOfDisplay(window, rotation), minimum, maximum);

		return
		{
			.m_Display = SwapchainSizeOfDisplay(swapchain, rotation), // trading the axes twice gives them back
			.m_Swapchain = swapchain,
		};
	}

	// The pixel of the upright UI picture (`display` pixels) that lands on swapchain pixel `target` once the content is turned
	// `rotation` clockwise. Turning a W x H picture 90 degrees clockwise moves its pixel (x, y) to (H - 1 - y, x), so the
	// swapchain pixel (u, v) shows the picture's pixel (v, H - 1 - u); 180 and 270 follow the same way.
	constexpr Pixel DisplayPixelOfSwapchainPixel(Pixel target, PixelSize display, SurfaceRotation rotation)
	{
		switch (rotation)
		{
			case SurfaceRotation::CLOCKWISE_90:
				return
				{
					.x = target.y,
					.y = display.m_Height - 1u - target.x,
				};

			case SurfaceRotation::CLOCKWISE_180:
				return
				{
					.x = display.m_Width - 1u - target.x,
					.y = display.m_Height - 1u - target.y,
				};

			case SurfaceRotation::CLOCKWISE_270:
				return
				{
					.x = display.m_Width - 1u - target.y,
					.y = target.x,
				};

			case SurfaceRotation::NONE: break;
		}

		return target;
	}

	// The clip-space position in the swapchain image of the upright UI's clip-space position `clip` (x right, y down, -1..1).
	// From the pixel rule above: swapchain u = H - y, v = x for 90 degrees, which in clip space is (-clip.y, clip.x).
	constexpr core::Vec2 SwapchainClipOfDisplayClip(core::Vec2 clip, SurfaceRotation rotation)
	{
		switch (rotation)
		{
			case SurfaceRotation::CLOCKWISE_90: return { -clip.y, clip.x };

			case SurfaceRotation::CLOCKWISE_180: return { -clip.x, -clip.y };

			case SurfaceRotation::CLOCKWISE_270: return { clip.y, -clip.x };

			case SurfaceRotation::NONE: break;
		}

		return clip;
	}

	// The upright UI point under swapchain point `point`, both continuous (a pixel's centre is its index + 0.5); `display` is
	// the upright size in the same unit. The inverse of SwapchainRectOfDisplayRect's corner rule.
	constexpr core::Vec2 DisplayPointOfSwapchainPoint(core::Vec2 point, core::Vec2 display, SurfaceRotation rotation)
	{
		switch (rotation)
		{
			case SurfaceRotation::CLOCKWISE_90: return { point.y, display.y - point.x };

			case SurfaceRotation::CLOCKWISE_180: return { display.x - point.x, display.y - point.y };

			case SurfaceRotation::CLOCKWISE_270: return { display.x - point.y, point.x };

			case SurfaceRotation::NONE: break;
		}

		return point;
	}

	// The swapchain rectangle covering upright rectangle `rect`; `display` is the upright size in the rectangle's unit. Used for
	// the scissor rectangles, which the GPU applies in swapchain pixels.
	constexpr PlaneRect SwapchainRectOfDisplayRect(PlaneRect rect, core::Vec2 display, SurfaceRotation rotation)
	{
		switch (rotation)
		{
			case SurfaceRotation::CLOCKWISE_90:
				return
				{
					.m_Min = { display.y - rect.m_Max.y, rect.m_Min.x },
					.m_Max = { display.y - rect.m_Min.y, rect.m_Max.x },
				};

			case SurfaceRotation::CLOCKWISE_180:
				return
				{
					.m_Min = { display.x - rect.m_Max.x, display.y - rect.m_Max.y },
					.m_Max = { display.x - rect.m_Min.x, display.y - rect.m_Min.y },
				};

			case SurfaceRotation::CLOCKWISE_270:
				return
				{
					.m_Min = { rect.m_Min.y, display.x - rect.m_Max.x },
					.m_Max = { rect.m_Max.y, display.x - rect.m_Min.x },
				};

			case SurfaceRotation::NONE: break;
		}

		return rect;
	}
} // namespace editor
