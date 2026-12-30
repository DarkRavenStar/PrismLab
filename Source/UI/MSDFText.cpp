// Source/UI/MSDFText.cpp
// Text layout on the MSDF atlas, the text style, and the C++ twin of the text fragment shader (Source/Render/Shaders/MSDFText.hlsl).
// Keep ShadeMSDFPixel and the shader in step: the GPU golden test compares them.

#include "UI/MSDFText.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace
{

	constexpr u32 REPLACEMENT_CHARACTER = 0xfffdu;
	// The smallest code point a UTF-8 sequence of this many bytes may encode (index 2 to 4).
	constexpr u32 SMALLEST_CODEPOINT_OF_LENGTH[] = { 0u, 0u, 0x80u, 0x800u, 0x10000u };
	constexpr u32 FIRST_SURROGATE = 0xd800u;
	constexpr u32 LAST_SURROGATE = 0xdfffu;
	constexpr u32 LAST_CODEPOINT = 0x10ffffu;
	constexpr u32 FALLBACK_CODEPOINT = '?';
	constexpr f32 HALF = 0.5f;
	constexpr f32 BYTE_MAX = 255.0f;
	constexpr f32 MIN_ALPHA = 1.0e-6f;
	constexpr f32 MIN_SOFTNESS = 1.0e-6f;
	constexpr size_t ATLAS_CHANNEL_COUNT = 4; // RGBA8 texels of MSDFAtlas::m_Pixels

	f32 Median(f32 a, f32 b, f32 c)
	{
		return std::max(std::min(a, b), std::min(std::max(a, b), c));
	}

	f32 Saturate(f32 value)
	{
		return std::clamp(value, 0.0f, 1.0f);
	}

	// Coverage of a smooth edge: 0 outside, 1 inside, a ramp of total width 2 * halfWidth (field units) centred on the edge.
	f32 EdgeCoverage(f32 signedDistance, f32 halfWidth)
	{
		return Saturate(signedDistance / (2.0f * halfWidth) + HALF);
	}

	f32 AbsoluteValue(f32 value)
	{
		return value < 0.0f ? -value : value;
	}

	// Golden-ratio multiplier of Fibonacci hashing: spreads the pair keys over the slots.
	constexpr u64 KERNING_HASH_MULTIPLIER = 0x9e3779b97f4a7c15ull;
	constexpr u32 KERNING_HASH_WORD_BITS = 64;
	constexpr u32 KERNING_MIN_CAPACITY = 16;

	u64 KerningKey(u32 left, u32 right)
	{
		return (static_cast<u64>(left) << 32) | right;
	}

	// The first slot to probe for `key` in a table of 2^tableBits slots.
	size_t KerningHomeSlot(u64 key, u32 tableBits)
	{
		return static_cast<size_t>((key * KERNING_HASH_MULTIPLIER) >> (KERNING_HASH_WORD_BITS - tableBits));
	}

	// The smallest number of bits whose power of two holds `capacity` slots (capacity >= 1).
	u32 KerningTableBits(size_t capacity)
	{
		return static_cast<u32>(std::bit_width(capacity - 1));
	}

	// Kerning by binary search over the sorted pairs: atlases without a built lookup (filled by hand).
	f32 KerningBySearch(const ui::MSDFAtlas& atlas, u32 left, u32 right)
	{
		const auto it = std::lower_bound
		(
			atlas.m_Kerning.begin(),
			atlas.m_Kerning.end(),
			ui::KerningPair
			{
				.m_LeftCodepoint = left,
				.m_RightCodepoint = right,
				.m_AdvanceEm = 0.0f,
			},
			[](const ui::KerningPair& a, const ui::KerningPair& b)
			{
				return a.m_LeftCodepoint != b.m_LeftCodepoint
					? a.m_LeftCodepoint < b.m_LeftCodepoint
					: a.m_RightCodepoint < b.m_RightCodepoint;
			}
		);

		const bool hasPair = it != atlas.m_Kerning.end();

		if (hasPair && it->m_LeftCodepoint == left && it->m_RightCodepoint == right)
		{
			return it->m_AdvanceEm;
		}

		return 0.0f;
	}

	f32 KerningBetween(const ui::MSDFAtlas& atlas, u32 left, u32 right)
	{
		if (atlas.m_Kerning.empty())
		{
			return 0.0f;
		}

		const size_t kerningCount = atlas.m_Kerning.size();
		const bool isTableEmpty = atlas.m_KerningTable.empty();

		if (atlas.m_LookupKerningCount != kerningCount || isTableEmpty)
		{
			return KerningBySearch(atlas, left, right);
		}

		// O(1): hash the pair, probe until the key or an empty slot
		const u64 key = KerningKey(left, right);
		const size_t mask = atlas.m_KerningTable.size() - 1;
		size_t slot = KerningHomeSlot(key, KerningTableBits(atlas.m_KerningTable.size()));

		while (atlas.m_KerningTable[slot].m_Key != ui::EMPTY_KERNING_KEY)
		{
			if (atlas.m_KerningTable[slot].m_Key == key)
			{
				return atlas.m_KerningTable[slot].m_AdvanceEm;
			}

			slot = (slot + 1) & mask;
		}

		return 0.0f;
	}

	const ui::GlyphRecord* FindGlyphOrFallback(const ui::MSDFAtlas& atlas, u32 codepoint)
	{
		const ui::GlyphRecord* glyph = FindGlyph(atlas, codepoint);

		return glyph != nullptr ? glyph : FindGlyph(atlas, FALLBACK_CODEPOINT);
	}

	// Blends a shaded (non-premultiplied) pixel over an RGBA8 target pixel, in place.
	void BlendSourceOver(const f32 (&source)[4], u8* target)
	{
		for (u32 c = 0; c < 3; ++c)
		{
			const f32 destination = static_cast<f32>(target[c]) / BYTE_MAX;
			target[c] =
				static_cast<u8>(std::lround(Saturate(source[c] * source[3] + destination * (1.0f - source[3])) * BYTE_MAX));
		}

		const f32 destinationAlpha = static_cast<f32>(target[3]) / BYTE_MAX;
		target[3] = static_cast<u8>(std::lround(Saturate(source[3] + destinationAlpha * (1.0f - source[3])) * BYTE_MAX));
	}

	// True when the atlas has at least one texel and its pixel array holds every texel it claims. The test divides the array
	// size instead of multiplying the texel count, which wraps for a huge claimed size; both sides also have to fit the i32
	// the sampler clamps with.
	bool HasAtlasTexels(const ui::MSDFAtlas& atlas)
	{
		constexpr u32 MAX_ATLAS_SIDE = static_cast<u32>(std::numeric_limits<i32>::max());
		const bool isSideInRange = atlas.m_Width <= MAX_ATLAS_SIDE && atlas.m_Height <= MAX_ATLAS_SIDE;
		const u64 texelCount = u64{ atlas.m_Width } * atlas.m_Height;
		const u64 storedTexelCount = atlas.m_Pixels.size() / ATLAS_CHANNEL_COUNT;

		return isSideInRange && texelCount != 0 && storedTexelCount >= texelCount;
	}

	// Builds the open-addressing table of the kerning pairs of `atlas`: `capacity` slots (a power of two, half full at most).
	void FillKerningTable(ui::MSDFAtlas& atlas, size_t capacity)
	{
		atlas.m_KerningTable.assign(capacity, ui::KerningSlot{});
		const size_t mask = capacity - 1;
		const u32 tableBits = KerningTableBits(capacity);

		for (const ui::KerningPair& pair : atlas.m_Kerning)
		{
			const u64 key = KerningKey(pair.m_LeftCodepoint, pair.m_RightCodepoint);
			size_t slot = KerningHomeSlot(key, tableBits);

			while (atlas.m_KerningTable[slot].m_Key != ui::EMPTY_KERNING_KEY && atlas.m_KerningTable[slot].m_Key != key)
			{
				slot = (slot + 1) & mask;
			}

			atlas.m_KerningTable[slot] = ui::KerningSlot{ .m_Key = key, .m_AdvanceEm = pair.m_AdvanceEm };
		}
	}

	// Shades the pixels a glyph quad covers into `rgba` (width x height texels); the quad has finite corners and a size.
	void ShadeQuadPixels
	(
		const ui::MSDFAtlas& atlas,
		const ui::TextUniforms& uniforms,
		const ui::TextVertex& topLeft,
		const ui::TextVertex& bottomRight,
		u32 width,
		u32 height,
		u8* rgba
	)
	{
		const f32 quadWidth = bottomRight.x - topLeft.x;
		const f32 quadHeight = bottomRight.y - topLeft.y;
		const f32 uvPerPixelX = (bottomRight.m_U - topLeft.m_U) / quadWidth;
		const f32 uvPerPixelY = (bottomRight.m_V - topLeft.m_V) / quadHeight;
		const f32 screenRange = ui::ScreenPixelRange(uniforms, uvPerPixelX, uvPerPixelY);
		const f32 fill[4] =
		{
			static_cast<f32>(topLeft.m_Color & 0xff) / BYTE_MAX,
			static_cast<f32>((topLeft.m_Color >> 8) & 0xff) / BYTE_MAX,
			static_cast<f32>((topLeft.m_Color >> 16) & 0xff) / BYTE_MAX,
			static_cast<f32>((topLeft.m_Color >> 24) & 0xff) / BYTE_MAX,
		};

		// clamped as floats first: a corner far off the target must not overflow the i32 cast
		const f32 maxCoordinate = static_cast<f32>(std::max(width, height));
		const i32 firstX = std::max(static_cast<i32>(std::ceil(std::clamp(topLeft.x - HALF, -1.0f, maxCoordinate))), 0);
		const i32 lastX = std::min
		(
			static_cast<i32>(std::ceil(std::clamp(bottomRight.x - HALF, -1.0f, maxCoordinate))) - 1,
			static_cast<i32>(width) - 1
		);

		const i32 firstY = std::max(static_cast<i32>(std::ceil(std::clamp(topLeft.y - HALF, -1.0f, maxCoordinate))), 0);
		const i32 lastY = std::min
		(
			static_cast<i32>(std::ceil(std::clamp(bottomRight.y - HALF, -1.0f, maxCoordinate))) - 1,
			static_cast<i32>(height) - 1
		);

		for (i32 y = firstY; y <= lastY; ++y)
		{
			for (i32 x = firstX; x <= lastX; ++x)
			{
				const f32 u = topLeft.m_U + (static_cast<f32>(x) + HALF - topLeft.x) * uvPerPixelX;
				const f32 v = topLeft.m_V + (static_cast<f32>(y) + HALF - topLeft.y) * uvPerPixelY;
				f32 source[4];
				ui::ShadeMSDFPixel(atlas, uniforms, u, v, screenRange, fill, source);
				u8* target = rgba + (static_cast<size_t>(y) * width + static_cast<size_t>(x)) * 4;
				BlendSourceOver(source, target);
			}
		}
	}
} // namespace

namespace ui
{
	u32 DecodeUTF8(const char*& text)
	{
		const u8* bytes = reinterpret_cast<const u8*>(text);
		const u8 lead = bytes[0];

		if (lead < 0x80)
		{
			text += 1;

			return lead;
		}

		u32 length = 0;
		u32 codepoint = 0;

		if ((lead & 0xe0) == 0xc0)
		{
			length = 2;
			codepoint = lead & 0x1f;
		}
		else if ((lead & 0xf0) == 0xe0)
		{
			length = 3;
			codepoint = lead & 0x0f;
		}
		else if ((lead & 0xf8) == 0xf0)
		{
			length = 4;
			codepoint = lead & 0x07;
		}
		else
		{
			text += 1;

			return REPLACEMENT_CHARACTER;
		}

		for (u32 i = 1; i < length; ++i)
		{
			if ((bytes[i] & 0xc0) != 0x80) // also stops at the terminating zero
			{
				text += i;

				return REPLACEMENT_CHARACTER;
			}
			codepoint = (codepoint << 6) | (bytes[i] & 0x3f);
		}

		text += length;
		// Well-formed in shape but no character: an overlong form (the zero among them), half of a surrogate pair, or
		// past the end of Unicode.
		const bool isOverlong = codepoint < SMALLEST_CODEPOINT_OF_LENGTH[length];
		const bool isSurrogate = codepoint >= FIRST_SURROGATE && codepoint <= LAST_SURROGATE;

		return isOverlong || isSurrogate || codepoint > LAST_CODEPOINT
			? REPLACEMENT_CHARACTER
			: codepoint;
	}

	void BuildGlyphLookup(ui::MSDFAtlas& atlas)
	{
		for (u16& index : atlas.m_ByteGlyphIndex)
		{
			index = NO_GLYPH_INDEX;
		}

		for (size_t i = 0; i < atlas.m_Glyphs.size() && i < NO_GLYPH_INDEX; ++i)
		{
			const u32 codepoint = atlas.m_Glyphs[i].m_Codepoint;

			if (codepoint < DIRECT_GLYPH_TABLE_SIZE)
			{
				atlas.m_ByteGlyphIndex[codepoint] = static_cast<u16>(i);
			}
		}

		atlas.m_LookupGlyphCount = static_cast<u32>(atlas.m_Glyphs.size());

		// at most half full, so a probe always meets an empty slot
		size_t capacity = KERNING_MIN_CAPACITY;

		while (capacity < atlas.m_Kerning.size() * 2)
		{
			capacity *= 2;
		}

		atlas.m_KerningTable.clear();

		if (!atlas.m_Kerning.empty())
		{
			FillKerningTable(atlas, capacity);
		}

		atlas.m_LookupKerningCount = static_cast<u32>(atlas.m_Kerning.size());
	}

	const ui::GlyphRecord* FindGlyph(const ui::MSDFAtlas& atlas, u32 codepoint)
	{
		// O(1) for ASCII and Latin-1 once the lookup is built; a stale or missing table falls back to the search
		const size_t glyphCount = atlas.m_Glyphs.size();
		const bool hasGlyphs = !atlas.m_Glyphs.empty();

		if (atlas.m_LookupGlyphCount == glyphCount && hasGlyphs && codepoint < DIRECT_GLYPH_TABLE_SIZE)
		{
			const u16 index = atlas.m_ByteGlyphIndex[codepoint];

			// a same-size edit of m_Glyphs (codepoints changed in place) must neither return another glyph nor hide a new one:
			// check the hit, else search (a code point the atlas lacks is a miss in the search too)
			if (index != NO_GLYPH_INDEX && index < glyphCount && atlas.m_Glyphs[index].m_Codepoint == codepoint)
			{
				return &atlas.m_Glyphs[index];
			}
		}

		const auto it = std::lower_bound
		(
			atlas.m_Glyphs.begin(),
			atlas.m_Glyphs.end(),
			codepoint,
			[](const ui::GlyphRecord& glyph, u32 value)
			{
				return glyph.m_Codepoint < value;
			}
		);

		const bool hasCandidate = it != atlas.m_Glyphs.end();

		return hasCandidate && it->m_Codepoint == codepoint ? &*it : nullptr;
	}

	f32 MeasureTextWidth(const ui::MSDFAtlas& atlas, const char* utf8, f32 pixelsPerEm)
	{
		f32 widthEm = 0.0f;
		u32 previous = NO_CODEPOINT;

		while (utf8 != nullptr && *utf8 != '\0')
		{
			const u32 codepoint = DecodeUTF8(utf8);
			const ui::GlyphRecord* glyph = FindGlyphOrFallback(atlas, codepoint);

			if (glyph == nullptr)
			{
				continue;
			}

			if (previous != NO_CODEPOINT)
			{
				widthEm += KerningBetween(atlas, previous, glyph->m_Codepoint);
			}

			widthEm += glyph->m_AdvanceEm;
			previous = glyph->m_Codepoint;
		}

		return widthEm * pixelsPerEm;
	}

	u32 AppendTextQuads
	(
		const ui::MSDFAtlas& atlas,
		const char* utf8,
		f32 pixelsPerEm,
		f32 x,
		f32 baselineY,
		u32 color,
		f32 expandEm,
		std::vector<TextVertex>& vertices
	)
	{
		u32 quadCount = 0;
		f32 penEm = 0.0f;
		u32 previous = NO_CODEPOINT;
		const f32 inverseWidth = atlas.m_Width > 0 ? 1.0f / static_cast<f32>(atlas.m_Width) : 0.0f;
		const f32 inverseHeight = atlas.m_Height > 0 ? 1.0f / static_cast<f32>(atlas.m_Height) : 0.0f;
		const f32 expandTexels = expandEm * atlas.m_PixelsPerEm;

		while (utf8 != nullptr && *utf8 != '\0')
		{
			const u32 codepoint = DecodeUTF8(utf8);
			const ui::GlyphRecord* glyph = FindGlyphOrFallback(atlas, codepoint);

			if (glyph == nullptr)
			{
				continue;
			}

			if (previous != NO_CODEPOINT)
			{
				penEm += KerningBetween(atlas, previous, glyph->m_Codepoint);
			}

			if (glyph->m_AtlasWidth > 0 && glyph->m_AtlasHeight > 0)
			{
				const f32 left = x + (penEm + glyph->m_LeftEm - expandEm) * pixelsPerEm;
				const f32 right = x + (penEm + glyph->m_RightEm + expandEm) * pixelsPerEm;
				const f32 top = baselineY - (glyph->m_TopEm + expandEm) * pixelsPerEm;
				const f32 bottom = baselineY - (glyph->m_BottomEm - expandEm) * pixelsPerEm;
				const f32 u0 = (static_cast<f32>(glyph->m_AtlasX) - expandTexels) * inverseWidth;
				const f32 u1 = (static_cast<f32>(glyph->m_AtlasX + glyph->m_AtlasWidth) + expandTexels) * inverseWidth;
				const f32 v0 = (static_cast<f32>(glyph->m_AtlasY) - expandTexels) * inverseHeight;
				const f32 v1 = (static_cast<f32>(glyph->m_AtlasY + glyph->m_AtlasHeight) + expandTexels) * inverseHeight;
				vertices.push_back
				(
					{
						.x = left,
						.y = top,
						.m_U = u0,
						.m_V = v0,
						.m_Color = color,
					}
				);

				vertices.push_back
				(
					{
						.x = right,
						.y = top,
						.m_U = u1,
						.m_V = v0,
						.m_Color = color,
					}
				);

				vertices.push_back
				(
					{
						.x = right,
						.y = bottom,
						.m_U = u1,
						.m_V = v1,
						.m_Color = color,
					}
				);

				vertices.push_back
				(
					{
						.x = left,
						.y = bottom,
						.m_U = u0,
						.m_V = v1,
						.m_Color = color,
					}
				);

				++quadCount;
			}

			penEm += glyph->m_AdvanceEm;
			previous = glyph->m_Codepoint;
		}

		return quadCount;
	}

	f32 MaxStyleReachEm(const ui::MSDFAtlas& atlas)
	{
		return atlas.m_PixelsPerEm > 0.0f
			? HALF * atlas.m_FieldRangePixels / atlas.m_PixelsPerEm
			: 0.0f;
	}

	f32 StyleReachEm(const TextStyle& style)
	{
		const f32 boldReach = std::max(style.m_Weight, 0.0f);
		f32 reach = std::max(AbsoluteValue(style.m_Weight), style.m_OutlineWidth + boldReach);

		if (style.m_ShadowColor[3] > 0.0f)
		{
			const f32 offset = std::max(AbsoluteValue(style.m_ShadowOffsetX), AbsoluteValue(style.m_ShadowOffsetY));

			reach = std::max(reach, offset + style.m_ShadowSoftness + style.m_OutlineWidth + boldReach);
		}

		return reach;
	}

	TextStyle ClampTextStyle(const ui::MSDFAtlas& atlas, const TextStyle& style)
	{
		const f32 limit = std::max(0.0f, MaxStyleReachEm(atlas));
		TextStyle result = style;
		result.m_Weight = std::clamp(style.m_Weight, -limit, limit);
		const f32 boldReach = std::max(result.m_Weight, 0.0f);
		result.m_OutlineWidth = std::clamp(style.m_OutlineWidth, 0.0f, std::max(0.0f, limit - boldReach));
		const f32 used = result.m_OutlineWidth + boldReach;
		result.m_ShadowSoftness = std::clamp(style.m_ShadowSoftness, 0.0f, std::max(0.0f, limit - used));
		const f32 offsetLimit = std::max(0.0f, limit - used - result.m_ShadowSoftness);
		const f32 offset = std::max(AbsoluteValue(style.m_ShadowOffsetX), AbsoluteValue(style.m_ShadowOffsetY));

		const f32 factor = offset > offsetLimit && offset > 0.0f ? offsetLimit / offset : 1.0f;
		result.m_ShadowOffsetX = style.m_ShadowOffsetX * factor;
		result.m_ShadowOffsetY = style.m_ShadowOffsetY * factor;

		return result;
	}

	TextUniforms BuildTextUniforms(const ui::MSDFAtlas& atlas, const TextStyle& style)
	{
		const TextStyle clamped = ClampTextStyle(atlas, style);
		TextUniforms uniforms;
		uniforms.m_FieldRangePixels = atlas.m_FieldRangePixels;
		uniforms.m_AtlasWidth = static_cast<f32>(atlas.m_Width);
		uniforms.m_AtlasHeight = static_cast<f32>(atlas.m_Height);
		uniforms.m_EmToField = atlas.m_FieldRangePixels > 0.0f ? atlas.m_PixelsPerEm / atlas.m_FieldRangePixels : 0.0f;
		uniforms.m_Weight = clamped.m_Weight * uniforms.m_EmToField;
		uniforms.m_OutlineWidth = clamped.m_OutlineWidth * uniforms.m_EmToField;
		uniforms.m_ShadowSoftness = clamped.m_ShadowSoftness * uniforms.m_EmToField;
		uniforms.m_ShadowOffsetU =
			atlas.m_Width > 0
				? clamped.m_ShadowOffsetX * atlas.m_PixelsPerEm / uniforms.m_AtlasWidth
				: 0.0f;
		uniforms.m_ShadowOffsetV =
			atlas.m_Height > 0
				? clamped.m_ShadowOffsetY * atlas.m_PixelsPerEm / uniforms.m_AtlasHeight
				: 0.0f;
		std::memcpy(uniforms.m_OutlineColor, clamped.m_OutlineColor, sizeof uniforms.m_OutlineColor);

		std::memcpy(uniforms.m_ShadowColor, clamped.m_ShadowColor, sizeof uniforms.m_ShadowColor);

		// No outline colour alpha or shadow alpha means the effect is off: zero width / alpha keeps the shader branch-free.
		if (clamped.m_OutlineWidth <= 0.0f)
		{
			uniforms.m_OutlineColor[3] = 0.0f;
		}

		return uniforms;
	}

	f32 ScreenPixelRange(const TextUniforms& uniforms, f32 uvPerPixelX, f32 uvPerPixelY)
	{
		// unitRange = range / atlas size; screenTexSize = 1 / fwidth(uv); screenPxRange = 0.5 * dot(unitRange, screenTexSize)
		const f32 ranged = HALF *
			(uniforms.m_FieldRangePixels / uniforms.m_AtlasWidth / std::max(uvPerPixelX, 1.0e-12f) +
			 uniforms.m_FieldRangePixels / uniforms.m_AtlasHeight / std::max(uvPerPixelY, 1.0e-12f));

		return std::max(ranged, MIN_SCREEN_PIXEL_RANGE);
	}

	void SampleAtlas(const ui::MSDFAtlas& atlas, f32 u, f32 v, f32 rgb[3])
	{
		// An empty or short pixel array has nothing to sample (the clamp below needs at least one texel), and a non-finite
		// coordinate has no texel: both read as black, outside every glyph.
		const f32 x = u * static_cast<f32>(atlas.m_Width) - HALF;
		const f32 y = v * static_cast<f32>(atlas.m_Height) - HALF;

		const bool isXFinite = std::isfinite(x);
		const bool isYFinite = std::isfinite(y);
		const bool isCoordinateFinite = isXFinite && isYFinite;
		const bool hasTexels = HasAtlasTexels(atlas);

		if (!hasTexels || !isCoordinateFinite)
		{
			rgb[0] = rgb[1] = rgb[2] = 0.0f;

			return;
		}

		// a far-out coordinate would overflow the i32 cast; one texel past the edge clamps to the same edge texel
		const f32 baseX = std::floor(std::clamp(x, -1.0f, static_cast<f32>(atlas.m_Width)));
		const f32 baseY = std::floor(std::clamp(y, -1.0f, static_cast<f32>(atlas.m_Height)));
		const f32 fractionX = std::clamp(x, -1.0f, static_cast<f32>(atlas.m_Width)) - baseX;
		const f32 fractionY = std::clamp(y, -1.0f, static_cast<f32>(atlas.m_Height)) - baseY;
		const i32 maxX = static_cast<i32>(atlas.m_Width) - 1;
		const i32 maxY = static_cast<i32>(atlas.m_Height) - 1;
		rgb[0] = rgb[1] = rgb[2] = 0.0f;

		for (u32 corner = 0; corner < 4; ++corner)
		{
			const u32 dx = corner & 1;
			const u32 dy = corner >> 1;
			const i32 texelX = std::clamp(static_cast<i32>(baseX) + static_cast<i32>(dx), 0, maxX);
			const i32 texelY = std::clamp(static_cast<i32>(baseY) + static_cast<i32>(dy), 0, maxY);
			const f32 weight = (dx != 0 ? fractionX : 1.0f - fractionX) * (dy != 0 ? fractionY : 1.0f - fractionY);

			const u8* texel = &atlas.m_Pixels[(static_cast<size_t>(texelY) * atlas.m_Width + texelX) * 4];

			for (u32 c = 0; c < 3; ++c)
			{
				rgb[c] += weight * static_cast<f32>(texel[c]) / BYTE_MAX;
			}
		}
	}

	void ShadeMSDFPixel
	(
		const ui::MSDFAtlas& atlas,
		const TextUniforms& uniforms,
		f32 u,
		f32 v,
		f32 screenPixelRange,
		const f32 fill[4],
		f32 out[4]
	)
	{
		const f32 antiAliasHalfWidth = HALF / screenPixelRange;
		f32 rgb[3];
		SampleAtlas(atlas, u, v, rgb);
		const f32 distance = Median(rgb[0], rgb[1], rgb[2]) - HALF + uniforms.m_Weight;
		// Fill over outline over shadow, premultiplied, then back to straight alpha.
		const f32 fillAlpha = EdgeCoverage(distance, antiAliasHalfWidth) * fill[3];
		f32 premultiplied[3] = { fill[0] * fillAlpha, fill[1] * fillAlpha, fill[2] * fillAlpha };
		f32 alpha = fillAlpha;
		const f32 outlineAlpha =
			EdgeCoverage(distance + uniforms.m_OutlineWidth, antiAliasHalfWidth) * uniforms.m_OutlineColor[3];

		for (u32 c = 0; c < 3; ++c)
		{
			premultiplied[c] += uniforms.m_OutlineColor[c] * outlineAlpha * (1.0f - alpha);
		}

		alpha += outlineAlpha * (1.0f - alpha);

		if (uniforms.m_ShadowColor[3] > 0.0f)
		{
			f32 shadowRgb[3];
			SampleAtlas(atlas, u - uniforms.m_ShadowOffsetU, v - uniforms.m_ShadowOffsetV, shadowRgb);

			const f32 shadowDistance = Median(shadowRgb[0], shadowRgb[1], shadowRgb[2]) - HALF + uniforms.m_Weight;
			const f32 shadowHalfWidth = std::max(uniforms.m_ShadowSoftness, std::max(antiAliasHalfWidth, MIN_SOFTNESS));

			const f32 shadowAlpha =
				EdgeCoverage(shadowDistance + uniforms.m_OutlineWidth, shadowHalfWidth) * uniforms.m_ShadowColor[3];

			for (u32 c = 0; c < 3; ++c)
			{
				premultiplied[c] += uniforms.m_ShadowColor[c] * shadowAlpha * (1.0f - alpha);
			}

			alpha += shadowAlpha * (1.0f - alpha);
		}

		const f32 inverseAlpha = alpha > MIN_ALPHA ? 1.0f / alpha : 0.0f;
		out[0] = premultiplied[0] * inverseAlpha;
		out[1] = premultiplied[1] * inverseAlpha;
		out[2] = premultiplied[2] * inverseAlpha;
		out[3] = alpha;
	}

	void RasterizeTextQuads
	(
		const ui::MSDFAtlas& atlas,
		const TextStyle& style,
		const std::vector<TextVertex>& vertices,
		u32 width,
		u32 height,
		u8* rgba
	)
	{
		// Without texels there is no field to draw, and the atlas size in the pixel range below would be zero.
		if (!HasAtlasTexels(atlas))
		{
			return;
		}

		const TextUniforms uniforms = BuildTextUniforms(atlas, style);

		for (size_t quad = 0; quad + VERTICES_PER_GLYPH <= vertices.size(); quad += VERTICES_PER_GLYPH)
		{
			const TextVertex& topLeft = vertices[quad];
			const TextVertex& bottomRight = vertices[quad + 2];
			const f32 quadWidth = bottomRight.x - topLeft.x;
			const f32 quadHeight = bottomRight.y - topLeft.y;

			// a NaN or infinite corner has no pixel range: quadWidth <= 0 is false for NaN, so it is tested here
			const bool isLeftFinite = std::isfinite(topLeft.x);
			const bool isTopFinite = std::isfinite(topLeft.y);
			const bool isWidthFinite = std::isfinite(quadWidth);
			const bool isHeightFinite = std::isfinite(quadHeight);
			const bool isFiniteQuad = isLeftFinite && isTopFinite && isWidthFinite && isHeightFinite;

			// the texture coordinates of the two corners feed the pixel range: a NaN there would reach the coverage
			const bool isTopLeftUFinite = std::isfinite(topLeft.m_U);
			const bool isTopLeftVFinite = std::isfinite(topLeft.m_V);
			const bool isBottomRightUFinite = std::isfinite(bottomRight.m_U);
			const bool isBottomRightVFinite = std::isfinite(bottomRight.m_V);
			const bool areCoordinatesFinite =
				isTopLeftUFinite && isTopLeftVFinite && isBottomRightUFinite && isBottomRightVFinite;

			if (!isFiniteQuad || !areCoordinatesFinite || quadWidth <= 0.0f || quadHeight <= 0.0f)
			{
				continue;
			}

			ShadeQuadPixels(atlas, uniforms, topLeft, bottomRight, width, height, rgba);
		}
	}
} // namespace ui
