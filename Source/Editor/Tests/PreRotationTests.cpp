// Source/Editor/Tests/PreRotationTests.cpp
// Vulkan pre-rotation maths (Editor/PreRotation.h): swapchain sizes, the pixel rule, and the clip, point and scissor rules the
// shaders and the scissor code use, each checked against the pixel rule.

#include <initializer_list>
#include <iterator>

#include "doctest/doctest.h"

#include "Editor/PreRotation.h"

namespace
{
	// The Pixel 6 Pro in landscape at its default resolution: the window is 2340x1080, the panel is natively portrait.
	constexpr editor::PixelSize PHONE_LANDSCAPE =
	{
		.m_Width = 2340,
		.m_Height = 1080,
	};

	// Clip positions go through divisions by 7 and 3, so they match to a small fraction of a pixel, not exactly.
	constexpr f32 PIXEL_TOLERANCE = 1.0e-4f;
	constexpr f32 PIXEL_CENTRE = 0.5f;

	constexpr editor::SurfaceRotation ROTATIONS[] =
	{
		editor::SurfaceRotation::NONE,
		editor::SurfaceRotation::CLOCKWISE_90,
		editor::SurfaceRotation::CLOCKWISE_180,
		editor::SurfaceRotation::CLOCKWISE_270,
	};

	// A small picture keeps the exhaustive checks fast; its sides differ so a swapped axis shows.
	constexpr editor::PixelSize SMALL_PICTURE =
	{
		.m_Width = 7,
		.m_Height = 3,
	};

	bool IsSame(editor::Pixel a, editor::Pixel b)
	{
		return a.x == b.x && a.y == b.y;
	}

	core::Vec2 SizeOf(editor::PixelSize size)
	{
		return { static_cast<f32>(size.m_Width), static_cast<f32>(size.m_Height) };
	}

	core::Vec2 CentreOf(editor::Pixel pixel)
	{
		return { static_cast<f32>(pixel.x) + PIXEL_CENTRE, static_cast<f32>(pixel.y) + PIXEL_CENTRE };
	}

	// The forward turn of a W x H picture by `rotation` clockwise: where its pixel `source` lands in the swapchain image.
	editor::Pixel TurnClockwise(editor::Pixel source, editor::PixelSize display, editor::SurfaceRotation rotation)
	{
		switch (rotation)
		{
			case editor::SurfaceRotation::CLOCKWISE_90:
				return
				{
					.x = display.m_Height - 1u - source.y,
					.y = source.x,
				};

			case editor::SurfaceRotation::CLOCKWISE_180:
				return
				{
					.x = display.m_Width - 1u - source.x,
					.y = display.m_Height - 1u - source.y,
				};

			case editor::SurfaceRotation::CLOCKWISE_270:
				return
				{
					.x = source.y,
					.y = display.m_Width - 1u - source.x,
				};

			case editor::SurfaceRotation::NONE: break;
		}

		return source;
	}
} // namespace

TEST_CASE("PreRotationSwapchainTakesTheNativeSizeOnQuarterTurns")
{
	const editor::PixelSize turned = editor::SwapchainSizeOfDisplay(PHONE_LANDSCAPE, editor::SurfaceRotation::CLOCKWISE_90);
	CHECK(turned.m_Width == 1080);
	CHECK(turned.m_Height == 2340);

	const editor::PixelSize otherSide = editor::SwapchainSizeOfDisplay(PHONE_LANDSCAPE, editor::SurfaceRotation::CLOCKWISE_270);
	CHECK(otherSide.m_Width == 1080);
	CHECK(otherSide.m_Height == 2340);

	const editor::PixelSize upsideDown =
		editor::SwapchainSizeOfDisplay(PHONE_LANDSCAPE, editor::SurfaceRotation::CLOCKWISE_180);

	CHECK(upsideDown.m_Width == 2340);
	CHECK(upsideDown.m_Height == 1080);

	const editor::PixelSize desktop = editor::SwapchainSizeOfDisplay(PHONE_LANDSCAPE, editor::SurfaceRotation::NONE);
	CHECK(desktop.m_Width == 2340);
	CHECK(desktop.m_Height == 1080);

	CHECK_FALSE(editor::NeedsPreRotation(editor::SurfaceRotation::NONE));
	CHECK(editor::NeedsPreRotation(editor::SurfaceRotation::CLOCKWISE_90));
	CHECK(editor::NeedsPreRotation(editor::SurfaceRotation::CLOCKWISE_180));
	CHECK(editor::NeedsPreRotation(editor::SurfaceRotation::CLOCKWISE_270));
}

TEST_CASE("PreRotationPutsThePictureCornersWhereAClockwiseTurnMovesThem")
{
	// Hand-derived: turning a picture 90 degrees clockwise moves its top-left corner to the top-right of the swapchain image,
	// and the swapchain's top-left shows the picture's bottom-left.
	const editor::Pixel topLeftShows =
		editor::DisplayPixelOfSwapchainPixel({ .x = 0, .y = 0 }, PHONE_LANDSCAPE, editor::SurfaceRotation::CLOCKWISE_90);

	CHECK(topLeftShows.x == 0);
	CHECK(topLeftShows.y == 1079);

	const editor::Pixel topRightShows =
		editor::DisplayPixelOfSwapchainPixel({ .x = 1079, .y = 0 }, PHONE_LANDSCAPE, editor::SurfaceRotation::CLOCKWISE_90);

	CHECK(topRightShows.x == 0);
	CHECK(topRightShows.y == 0);

	// 270 degrees: the swapchain's top-left shows the picture's top-right.
	const editor::Pixel otherSideShows =
		editor::DisplayPixelOfSwapchainPixel({ .x = 0, .y = 0 }, PHONE_LANDSCAPE, editor::SurfaceRotation::CLOCKWISE_270);

	CHECK(otherSideShows.x == 2339);
	CHECK(otherSideShows.y == 0);

	// 180 degrees: the swapchain's top-left shows the picture's bottom-right.
	const editor::Pixel upsideDownShows =
		editor::DisplayPixelOfSwapchainPixel({ .x = 0, .y = 0 }, PHONE_LANDSCAPE, editor::SurfaceRotation::CLOCKWISE_180);

	CHECK(upsideDownShows.x == 2339);
	CHECK(upsideDownShows.y == 1079);
}

TEST_CASE("PreRotationReadsEachPicturePixelExactlyOnce")
{
	// Every rotation must be the exact inverse of the forward turn.
	constexpr editor::PixelSize picture = SMALL_PICTURE;

	for (const editor::SurfaceRotation rotation : ROTATIONS)
	{
		CAPTURE(static_cast<u32>(rotation));
		const editor::PixelSize target = editor::SwapchainSizeOfDisplay(picture, rotation);

		for (u32 y = 0; y < picture.m_Height; ++y)
		{
			for (u32 x = 0; x < picture.m_Width; ++x)
			{
				const editor::Pixel source = { .x = x, .y = y };
				const editor::Pixel landed = TurnClockwise(source, picture, rotation);
				REQUIRE(landed.x < target.m_Width);
				REQUIRE(landed.y < target.m_Height);
				CHECK(IsSame(editor::DisplayPixelOfSwapchainPixel(landed, picture, rotation), source));
			}
		}
	}
}

TEST_CASE("PreRotationClipTurnLandsEachPixelCentreOnItsTurnedPixel")
{
	// What the vertex shaders do (PreRotation.hlsli): the clip position of an upright pixel's centre, turned, is the centre of
	// the swapchain pixel the forward turn moves it to.
	const core::Vec2 display = SizeOf(SMALL_PICTURE);

	for (const editor::SurfaceRotation rotation : ROTATIONS)
	{
		CAPTURE(static_cast<u32>(rotation));
		const core::Vec2 target = SizeOf(editor::SwapchainSizeOfDisplay(SMALL_PICTURE, rotation));

		for (u32 y = 0; y < SMALL_PICTURE.m_Height; ++y)
		{
			for (u32 x = 0; x < SMALL_PICTURE.m_Width; ++x)
			{
				const editor::Pixel source = { .x = x, .y = y };
				const core::Vec2 centre = CentreOf(source);
				const core::Vec2 clip = { centre.x / display.x * 2.0f - 1.0f, centre.y / display.y * 2.0f - 1.0f };
				const core::Vec2 turned = editor::SwapchainClipOfDisplayClip(clip, rotation);
				const core::Vec2 landed = { (turned.x + 1.0f) * 0.5f * target.x, (turned.y + 1.0f) * 0.5f * target.y };
				const core::Vec2 expected = CentreOf(TurnClockwise(source, SMALL_PICTURE, rotation));
				CHECK(landed.x == doctest::Approx(expected.x).epsilon(PIXEL_TOLERANCE));
				CHECK(landed.y == doctest::Approx(expected.y).epsilon(PIXEL_TOLERANCE));
			}
		}
	}
}

TEST_CASE("PreRotationSwapchainPointReadsTheUprightPointOfItsPixel")
{
	// What the canvas pixel shaders do with SV_Position: a swapchain pixel's centre maps to the centre of the upright pixel it
	// shows. Whole and half numbers stay exact in floats, so the check is exact.
	const core::Vec2 display = SizeOf(SMALL_PICTURE);

	for (const editor::SurfaceRotation rotation : ROTATIONS)
	{
		CAPTURE(static_cast<u32>(rotation));
		const editor::PixelSize target = editor::SwapchainSizeOfDisplay(SMALL_PICTURE, rotation);

		for (u32 v = 0; v < target.m_Height; ++v)
		{
			for (u32 u = 0; u < target.m_Width; ++u)
			{
				const editor::Pixel swapchainPixel = { .x = u, .y = v };
				const core::Vec2 upright = editor::DisplayPointOfSwapchainPoint(CentreOf(swapchainPixel), display, rotation);
				const core::Vec2 expected =
					CentreOf(editor::DisplayPixelOfSwapchainPixel(swapchainPixel, SMALL_PICTURE, rotation));

				CHECK(upright == expected);
			}
		}
	}
}

TEST_CASE("PreRotationScissorOfAPixelIsItsTurnedPixel")
{
	// The scissor rule: the unit square of each upright pixel turns into the unit square of the swapchain pixel it lands on.
	const core::Vec2 display = SizeOf(SMALL_PICTURE);

	for (const editor::SurfaceRotation rotation : ROTATIONS)
	{
		CAPTURE(static_cast<u32>(rotation));

		for (u32 y = 0; y < SMALL_PICTURE.m_Height; ++y)
		{
			for (u32 x = 0; x < SMALL_PICTURE.m_Width; ++x)
			{
				const editor::Pixel source = { .x = x, .y = y };
				const editor::PlaneRect square =
				{
					.m_Min = { static_cast<f32>(x), static_cast<f32>(y) },
					.m_Max = { static_cast<f32>(x + 1u), static_cast<f32>(y + 1u) },
				};

				const editor::PlaneRect turned = editor::SwapchainRectOfDisplayRect(square, display, rotation);
				const editor::Pixel landed = TurnClockwise(source, SMALL_PICTURE, rotation);
				CHECK(turned.m_Min == core::Vec2{ static_cast<f32>(landed.x), static_cast<f32>(landed.y) });
				CHECK(turned.m_Max == core::Vec2{ static_cast<f32>(landed.x + 1u), static_cast<f32>(landed.y + 1u) });
			}
		}
	}
}

TEST_CASE("PreRotationTurnsThePhoneScissorByHand")
{
	// Hand-derived on the phone in landscape: the top-left 100x50 corner of the upright UI becomes, on the 90 degree side, the
	// strip x 1030..1080, y 0..100 at the top-right of the portrait swapchain image.
	const core::Vec2 display = SizeOf(PHONE_LANDSCAPE);
	const editor::PlaneRect corner =
	{
		.m_Min = { 0.0f, 0.0f },
		.m_Max = { 100.0f, 50.0f },
	};

	const editor::PlaneRect turned = editor::SwapchainRectOfDisplayRect(corner, display, editor::SurfaceRotation::CLOCKWISE_90);
	CHECK(turned.m_Min == core::Vec2{ 1030.0f, 0.0f });
	CHECK(turned.m_Max == core::Vec2{ 1080.0f, 100.0f });

	// the other landscape side: the bottom-left of the swapchain image, x 0..50, y 2240..2340
	const editor::PlaneRect otherSide =
		editor::SwapchainRectOfDisplayRect(corner, display, editor::SurfaceRotation::CLOCKWISE_270);

	CHECK(otherSide.m_Min == core::Vec2{ 0.0f, 2240.0f });
	CHECK(otherSide.m_Max == core::Vec2{ 50.0f, 2340.0f });
}

TEST_CASE("PreRotationDrawsEachQuarterTurnItself")
{
	constexpr u32 ALL_ROTATIONS = editor::SURFACE_TRANSFORM_IDENTITY | editor::SURFACE_TRANSFORM_ROTATE_90 |
		editor::SURFACE_TRANSFORM_ROTATE_180 | editor::SURFACE_TRANSFORM_ROTATE_270;

	const u32 transforms[] =
	{
		editor::SURFACE_TRANSFORM_IDENTITY,
		editor::SURFACE_TRANSFORM_ROTATE_90,
		editor::SURFACE_TRANSFORM_ROTATE_180,
		editor::SURFACE_TRANSFORM_ROTATE_270,
	};

	static_assert(std::size(transforms) == std::size(ROTATIONS), "one rotation per transform");

	for (size_t index = 0; index < std::size(transforms); ++index)
	{
		const editor::PreTransformChoice choice = editor::ChoosePreTransform(transforms[index], ALL_ROTATIONS);
		CHECK(choice.m_Transform == transforms[index]);
		CHECK(choice.m_Rotation == ROTATIONS[index]);
		CHECK(choice.m_IsMatched);
	}
}

TEST_CASE("PreRotationLeavesAMirroredTransformToTheCompositor")
{
	// VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR and ..._HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR: the UI cannot draw them.
	constexpr u32 MIRROR = 0x10;
	constexpr u32 MIRROR_ROTATE_90 = 0x20;
	constexpr u32 MIRRORS_AND_IDENTITY = MIRROR | MIRROR_ROTATE_90 | editor::SURFACE_TRANSFORM_IDENTITY;

	for (const u32 current : { MIRROR, MIRROR_ROTATE_90 })
	{
		// Identity supported: the swapchain declares identity, matching the upright picture the UI draws.
		const editor::PreTransformChoice composited = editor::ChoosePreTransform(current, MIRRORS_AND_IDENTITY);
		CHECK(composited.m_Transform == editor::SURFACE_TRANSFORM_IDENTITY);
		CHECK(composited.m_Rotation == editor::SurfaceRotation::NONE);
		CHECK(composited.m_IsMatched);

		// Only the mirrored transform supported: it must stay, and the mismatch is reported.
		const editor::PreTransformChoice unmatched = editor::ChoosePreTransform(current, current);
		CHECK(unmatched.m_Transform == current);
		CHECK(unmatched.m_Rotation == editor::SurfaceRotation::NONE);
		CHECK_FALSE(unmatched.m_IsMatched);
	}
}

TEST_CASE("PreRotationClampsTheTurnedSwapchainToTheSurfaceLimits")
{
	constexpr editor::PixelSize NO_MINIMUM =
	{
		.m_Width = 1,
		.m_Height = 1,
	};

	constexpr editor::PixelSize ROOMY_MAXIMUM =
	{
		.m_Width = 4096,
		.m_Height = 4096,
	};

	// Within the limits: the swapchain is the window turned, the UI the window itself.
	const editor::TurnedSizes phone =
		editor::TurnedSwapchainSizes(PHONE_LANDSCAPE, NO_MINIMUM, ROOMY_MAXIMUM, editor::SurfaceRotation::CLOCKWISE_90);

	CHECK(phone.m_Swapchain.m_Width == 1080);
	CHECK(phone.m_Swapchain.m_Height == 2340);
	CHECK(phone.m_Display.m_Width == 2340);
	CHECK(phone.m_Display.m_Height == 1080);

	// A maximum below the window (native orientation, 1000x2000): the swapchain stays inside it and the UI shrinks with it.
	constexpr editor::PixelSize SMALL_MAXIMUM =
	{
		.m_Width = 1000,
		.m_Height = 2000,
	};

	constexpr editor::SurfaceRotation QUARTER_TURNS[] =
	{
		editor::SurfaceRotation::CLOCKWISE_90,
		editor::SurfaceRotation::CLOCKWISE_270,
	};

	for (const editor::SurfaceRotation rotation : QUARTER_TURNS)
	{
		const editor::TurnedSizes clamped = editor::TurnedSwapchainSizes(PHONE_LANDSCAPE, NO_MINIMUM, SMALL_MAXIMUM, rotation);
		CHECK(clamped.m_Swapchain.m_Width == 1000);
		CHECK(clamped.m_Swapchain.m_Height == 2000);
		CHECK(clamped.m_Display.m_Width == 2000);
		CHECK(clamped.m_Display.m_Height == 1000);
	}

	// A minimum above the window: the swapchain grows to it.
	constexpr editor::PixelSize LARGE_MINIMUM =
	{
		.m_Width = 1200,
		.m_Height = 2400,
	};

	const editor::TurnedSizes grown =
		editor::TurnedSwapchainSizes(PHONE_LANDSCAPE, LARGE_MINIMUM, ROOMY_MAXIMUM, editor::SurfaceRotation::CLOCKWISE_90);

	CHECK(grown.m_Swapchain.m_Width == 1200);
	CHECK(grown.m_Swapchain.m_Height == 2400);
	CHECK(grown.m_Display.m_Width == 2400);
	CHECK(grown.m_Display.m_Height == 1200);

	// 180 degrees keeps the axes.
	const editor::TurnedSizes upsideDown =
		editor::TurnedSwapchainSizes(PHONE_LANDSCAPE, NO_MINIMUM, ROOMY_MAXIMUM, editor::SurfaceRotation::CLOCKWISE_180);

	CHECK(upsideDown.m_Swapchain.m_Width == 2340);
	CHECK(upsideDown.m_Swapchain.m_Height == 1080);
}
