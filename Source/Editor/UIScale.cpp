// Source/Editor/UIScale.cpp
#include "Editor/UIScale.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace editor
{
	bool IsValidUIScale(f32 scale)
	{
		return std::isfinite(scale) && scale >= MIN_UI_SCALE && scale <= MAX_UI_SCALE;
	}

	bool ParseUIScale(const char* text, f32& scale)
	{
		if (text == nullptr || *text == '\0')
		{
			return false;
		}

		char* end = nullptr;
		const f32 value = std::strtof(text, &end);

		if (end == text || *end != '\0' || !IsValidUIScale(value))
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

	f32 ResolveUIScale(
		f32 requested,
		bool isHeadless,
		f32 windowDisplayScale,
		f32 windowPixelDensity
	)
	{
		if (IsValidUIScale(requested))
		{
			return requested;
		}

		if (isHeadless)
		{
			return HEADLESS_UI_SCALE;
		}

		return DisplayUIScale(windowDisplayScale, windowPixelDensity);
	}
} // namespace editor
