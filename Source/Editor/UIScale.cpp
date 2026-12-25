// Source/Editor/UIScale.cpp

#include "Editor/UIScale.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace editor
{
	bool IsValidUIScale(f32 scale)
	{
		const bool isFinite = std::isfinite(scale);

		return isFinite && scale >= MIN_UI_SCALE && scale <= MAX_UI_SCALE;
	}

	bool ParseUIScale(const char* text, f32& scale)
	{
		if (text == nullptr || *text == '\0')
		{
			return false;
		}

		char* end = nullptr;
		const f32 value = std::strtof(text, &end);

		if (end == text || *end != '\0')
		{
			return false;
		}

		const bool isValid = IsValidUIScale(value);

		if (!isValid)
		{
			return false;
		}

		scale = value;

		return true;
	}

	f32 DisplayUIScale(f32 windowDisplayScale, f32 windowPixelDensity)
	{
		const f32 displayScale = std::isfinite(windowDisplayScale) && windowDisplayScale > 0.0f
			? windowDisplayScale
			: 1.0f;
		const f32 pixelDensity = std::isfinite(windowPixelDensity) && windowPixelDensity > 0.0f
			? windowPixelDensity
			: 1.0f;

		return std::clamp(displayScale / pixelDensity, MIN_UI_SCALE, MAX_UI_SCALE);
	}

	f32 FitUIScaleToScreen(f32 displayUIScale, WindowSize screen)
	{
		const i32 shortSide = std::min(screen.m_Width, screen.m_Height);

		if (shortSide <= 0)
		{
			return displayUIScale;
		}

		const f32 fitting = static_cast<f32>(shortSide) / MIN_SCREEN_SHORT_SIDE;
		const f32 smallest = displayUIScale * MIN_SCREEN_SCALE_SHARE;

		return std::clamp(std::clamp(fitting, smallest, displayUIScale), MIN_UI_SCALE, MAX_UI_SCALE);
	}

	f32 ResolveUIScale(f32 requested, bool isHeadless, f32 windowDisplayScale, f32 windowPixelDensity, WindowSize screen)
	{
		if (IsValidUIScale(requested))
		{
			return requested;
		}

		if (isHeadless)
		{
			return HEADLESS_UI_SCALE;
		}

		return FitUIScaleToScreen(DisplayUIScale(windowDisplayScale, windowPixelDensity), screen);
	}

	WindowSize FirstWindowSize(WindowSize size, f32 displayContentScale, WindowSize usableArea)
	{
		f32 scale = DisplayUIScale(displayContentScale, 1.0f);

		if (usableArea.m_Width > 0 && usableArea.m_Height > 0)
		{
			const f32 widthScale =
				MAX_FIRST_WINDOW_SHARE * static_cast<f32>(usableArea.m_Width) / static_cast<f32>(size.m_Width);

			const f32 heightScale =
				MAX_FIRST_WINDOW_SHARE * static_cast<f32>(usableArea.m_Height) / static_cast<f32>(size.m_Height);

			scale = std::min(scale, std::min(widthScale, heightScale));
		}

		scale = std::max(scale, 1.0f);

		return
		{
			.m_Width = static_cast<i32>(std::lround(static_cast<f32>(size.m_Width) * scale)),
			.m_Height = static_cast<i32>(std::lround(static_cast<f32>(size.m_Height) * scale)),
		};
	}
} // namespace editor
