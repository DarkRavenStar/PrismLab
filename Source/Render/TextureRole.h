// Source/Render/TextureRole.h
// What a texture is used for. It decides the codec (TextureCompression.h) and how the mip filter averages (MipFilter.h).

#pragma once

#include "Core/BasicTypes.h"

namespace render
{
	// What an image is used for; it decides the codec and the channels that matter.
	enum class TextureRole : u8
	{
		COLOR, // base colour: sRGB-encoded, four channels
		DATA, // linear four-channel data: metallic-roughness, occlusion packed with others, anything unknown
		NORMAL, // tangent-space normal: red and green are x and y, the shader rebuilds z (PBR.hlsl reads .xy)
		SINGLE_CHANNEL, // one channel in red (an occlusion map that no other slot shares)
		// COLOR whose alpha is ignored or means something else (opaque base colour, emissive, sheen), so it does not weight the
		// colour of the mip levels. COLOR's alpha is coverage (the base colour of a masked or blended material).
		OPAQUE_COLOR,
	};

	constexpr bool IsColorRole(TextureRole role)
	{
		return role == TextureRole::COLOR || role == TextureRole::OPAQUE_COLOR;
	}
} // namespace render
