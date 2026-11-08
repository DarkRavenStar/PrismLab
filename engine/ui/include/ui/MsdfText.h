// engine/ui/include/ui/MsdfText.h
// Crisp text at any zoom: a multi-channel signed distance field (MSDF) glyph atlas, text layout into textured quads, the style
// (weight, outline, shadow) and a CPU reference of the text shader.
//
// How it works in short: every glyph is converted once, at one size (FontSettings::m_PixelsPerEm), into a small RGB image whose
// channels hold signed distances to the glyph outline. A fragment shader takes the median of the three channels and turns the
// distance into coverage with a smooth step that is exactly one screen pixel wide, so edges stay sharp at 0.25x and at 8x
// with the same atlas. Corners stay sharp because the three channels see different parts of the outline.
//
// Host-free: no Dear ImGui and no GPU here. The GPU shader is source/render/shaders/MsdfText.hlsl; ShadeMsdfPixel below is the
// same math in C++ (the tests compare the two). The Dear ImGui adapter is ui/MsdfCanvasText.h.
//
// Usage:
//   ui::MsdfAtlas atlas;
//   ui::BuildMsdfAtlas(fontBytes, fontSize, ui::FontSettings{}, &jobSystem, atlas);   // at start-up; jobSystem may be null
//   std::vector<ui::TextVertex> vertices;
//   ui::AppendTextQuads(atlas, "Base Color", 16.0f * zoom, x, baselineY, 0xffffffff, 0.0f, vertices);
//   // upload atlas.m_Pixels (RGBA8, linear values, not sRGB) once; draw 6 indices per 4 vertices with the MSDF shader.
#pragma once

#include <vector>

#include <core/Allocator.h>
#include <core/BasicTypes.h>
#include <reflect/MetaTags.h>

namespace jobs
{
class JobSystem;
}

namespace ui
{
// ------------------------------------------------------------------------------------------------ named values
constexpr f32 DEFAULT_GLYPH_PIXELS_PER_EM =
    32.0f;  // atlas resolution: one glyph is about 20 x 24 texels plus its field margin
constexpr f32 DEFAULT_FIELD_RANGE_PIXELS =
    6.0f;  // distance range in atlas texels (3 texels outside and 3 inside the outline)
constexpr f32 DEFAULT_CORNER_ANGLE_DEGREES = 3.0f;  // msdfgen: an outline turning more than this is a corner
constexpr u32 DEFAULT_MAX_ATLAS_SIZE = 2048;
constexpr u32 VERTICES_PER_GLYPH = 4;
constexpr u32 INDICES_PER_GLYPH = 6;
constexpr f32 MIN_SCREEN_PIXEL_RANGE =
    1.0f;  // below one the edge ramp is wider than a pixel and text would blur (msdfgen README)
constexpr u32 NO_CODEPOINT = 0;

// Which library reads the glyph outlines, metrics and kerning of the font. Both give the same atlas for TrueType fonts (tested).
META_ENUM()
enum class GlyphOutlineBackend : u8
{
    FREETYPE,  // FreeType 2.14.3 (engine/ui/third_party/freetype): TrueType and CFF outlines, memory through the passed allocator
    STB_TRUETYPE,  // stb_truetype (public domain): one header, TrueType and basic CFF; allocates with the C heap
};

// Atlas generation settings. Reflected (inspector, JSON).
META_STRUCT(inspect)
struct FontSettings
{
    META_PROPERTY(tooltip = "Where glyph outlines come from: FreeType (default), or stb_truetype kept as the small alternative")
    GlyphOutlineBackend m_OutlineBackend = GlyphOutlineBackend::FREETYPE;
    f32 m_PixelsPerEm = DEFAULT_GLYPH_PIXELS_PER_EM;
    f32 m_FieldRangePixels = DEFAULT_FIELD_RANGE_PIXELS;
    f32 m_CornerAngleDegrees = DEFAULT_CORNER_ANGLE_DEGREES;
    u32 m_FirstCodepoint = 32;  // first range: ASCII
    u32 m_LastCodepoint = 126;
    u32 m_ExtraFirstCodepoint = 160;  // second range: Latin-1 supplement (0 = none)
    u32 m_ExtraLastCodepoint = 255;
    u32 m_MaxAtlasSize = DEFAULT_MAX_ATLAS_SIZE;  // the atlas grows by doubling up to this width and height
};

// How text looks. Lengths are in em (1 = the font size) so the same style scales with the zoom. The fill colour is per vertex.
// Effects can only reach as far as the field margin (MaxStyleReachEm); ClampTextStyle enforces that.
META_STRUCT(inspect)
struct TextStyle
{
    f32 m_Weight = 0.0f;  // em, positive makes the glyphs bolder, negative lighter
    f32 m_OutlineWidth = 0.0f;  // em, outside the glyph edge; 0 = no outline
    f32 m_OutlineColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };  // straight RGBA
    f32 m_ShadowOffsetX = 0.0f;  // em, right
    f32 m_ShadowOffsetY = 0.0f;  // em, down
    f32 m_ShadowSoftness = 0.0f;  // em, blur width of the shadow edge
    f32 m_ShadowColor[4] = { 0.0f, 0.0f, 0.0f, 0.5f };  // straight RGBA; alpha 0 = no shadow
};

// ------------------------------------------------------------------------------------------------ atlas
// One glyph of the atlas. The quad is given in em relative to the pen position on the baseline (y up) and already contains the
// field margin; the atlas rectangle is the glyph cell in texels (row 0 of the atlas is the top).
struct GlyphRecord
{
    u32 m_Codepoint = NO_CODEPOINT;
    f32 m_AdvanceEm = 0.0f;
    f32 m_LeftEm = 0.0f;
    f32 m_BottomEm = 0.0f;
    f32 m_RightEm = 0.0f;
    f32 m_TopEm = 0.0f;
    u16 m_AtlasX = 0;
    u16 m_AtlasY = 0;
    u16 m_AtlasWidth = 0;  // 0 for a glyph without outline (space): only the advance counts
    u16 m_AtlasHeight = 0;
};

struct KerningPair
{
    u32 m_LeftCodepoint = NO_CODEPOINT;
    u32 m_RightCodepoint = NO_CODEPOINT;
    f32 m_AdvanceEm = 0.0f;  // added to the advance of the left glyph (only the font's legacy 'kern' table is read)
};

// The generated atlas. Plain data: build it once, upload m_Pixels to a texture, keep it for the layout.
struct MsdfAtlas
{
    u32 m_Width = 0;
    u32 m_Height = 0;
    std::vector<u8> m_Pixels;  // RGBA8, m_Width x m_Height, row 0 on top; RGB = the three distance channels, A = 255
    std::vector<GlyphRecord> m_Glyphs;  // sorted by code point
    std::vector<KerningPair> m_Kerning;  // sorted by (left, right)
    f32 m_PixelsPerEm = DEFAULT_GLYPH_PIXELS_PER_EM;
    f32 m_FieldRangePixels = DEFAULT_FIELD_RANGE_PIXELS;
    f32 m_AscentEm = 0.0f;
    f32 m_DescentEm = 0.0f;  // negative
    f32 m_LineGapEm = 0.0f;
};

// Builds the atlas from the TrueType/OpenType file in memory (TrueType outlines and CFF outlines both work). The glyph fields are
// generated in parallel on `jobs` (the caller's job system; nullptr = on the calling thread). The result does not depend on the
// job system: the same bytes either way. Returns false for an unreadable font, an empty code point range or an atlas that
// would exceed FontSettings::m_MaxAtlasSize. `allocator` is the memory FreeType uses while it reads the font (FontSettings::
// m_OutlineBackend = FREETYPE; stb_truetype always uses the C heap); everything it allocates is released before the call returns.
bool BuildMsdfAtlas
(
    const void* fontData,
    size_t fontSize,
    const FontSettings& settings,
    jobs::JobSystem* jobs,
    MsdfAtlas& atlas,
    core::Allocator allocator = core::HeapAllocator()
);

// Half of the field range in em: the farthest an outline, shadow offset or weight can reach without leaving the glyph margin.
f32 MaxStyleReachEm(const MsdfAtlas& atlas);
// How far the style reaches in em (the larger of weight, outline and shadow offset plus softness), after clamping.
f32 StyleReachEm(const TextStyle& style);
// The style with every length limited to MaxStyleReachEm.
TextStyle ClampTextStyle(const MsdfAtlas& atlas, const TextStyle& style);

const GlyphRecord* FindGlyph(const MsdfAtlas& atlas, u32 codepoint);

// ------------------------------------------------------------------------------------------------ layout
// One corner of a glyph quad. Positions are screen pixels (y down), uv is normalised atlas coordinates (v down).
struct TextVertex
{
    f32 m_X = 0.0f;
    f32 m_Y = 0.0f;
    f32 m_U = 0.0f;
    f32 m_V = 0.0f;
    u32 m_Color = 0xffffffffu;  // ABGR, the Dear ImGui order (red in the low byte)
};

// Advance width of the text in pixels at `pixelsPerEm` (kerning included).
f32 MeasureTextWidth(const MsdfAtlas& atlas, const char* utf8, f32 pixelsPerEm);

// Appends one quad (4 vertices, indices 0 1 2 0 2 3) per visible glyph. The pen starts at (x, baselineY). `expandEm` grows every quad
// on all sides (use StyleReachEm of the style so outline and shadow are not cut off). Characters that are not in the atlas
// draw '?', or nothing if the atlas has no '?'. Returns the number of quads added.
u32 AppendTextQuads
(
    const MsdfAtlas& atlas,
    const char* utf8,
    f32 pixelsPerEm,
    f32 x,
    f32 baselineY,
    u32 color,
    f32 expandEm,
    std::vector<TextVertex>& vertices
);

// Decodes one UTF-8 sequence; returns the code point and advances `text`. Invalid bytes give U+FFFD.
u32 DecodeUtf8(const char*& text);

// ------------------------------------------------------------------------------------------------ shader math
// The fragment shader's inputs that depend on the atlas and the style, laid out as the constant buffer of MsdfText.hlsl
// (every row is 16 bytes). BuildTextUniforms fills it; the shader and ShadeMsdfPixel read the same numbers.
struct TextUniforms
{
    f32 m_FieldRangePixels = 0.0f;
    f32 m_AtlasWidth = 0.0f;
    f32 m_AtlasHeight = 0.0f;
    f32 m_EmToField =
        0.0f;  // atlas texels per em divided by the field range: converts em to distance units of the field
    f32 m_Weight = 0.0f;  // field units
    f32 m_OutlineWidth = 0.0f;  // field units
    f32 m_ShadowSoftness = 0.0f;  // field units
    f32 m_Reserved = 0.0f;
    f32 m_ShadowOffsetU = 0.0f;  // uv units
    f32 m_ShadowOffsetV = 0.0f;
    f32 m_ReservedUv[2] = {};
    f32 m_OutlineColor[4] = {};
    f32 m_ShadowColor[4] = {};
};
static_assert(sizeof(TextUniforms) == 80, "TextUniforms mirrors the HLSL constant buffer: five rows of 16 bytes");

TextUniforms BuildTextUniforms(const MsdfAtlas& atlas, const TextStyle& style);

// Screen pixels the field range spans for a quad whose uv changes by (uvPerPixelX, uvPerPixelY) per screen pixel (the shader gets
// this from fwidth(uv)); never below MIN_SCREEN_PIXEL_RANGE.
f32 ScreenPixelRange(const TextUniforms& uniforms, f32 uvPerPixelX, f32 uvPerPixelY);

// Bilinear sample of the atlas at normalised uv (clamped to the edge), RGB in 0..1.
void SampleAtlas(const MsdfAtlas& atlas, f32 u, f32 v, f32 rgb[3]);

// The fragment shader in C++: straight-alpha RGBA result for atlas coordinate (u, v), fill colour `fill` (straight RGBA, 0..1) and the
// screen pixel range of the quad.
void ShadeMsdfPixel
(
    const MsdfAtlas& atlas,
    const TextUniforms& uniforms,
    f32 u,
    f32 v,
    f32 screenPixelRange,
    const f32 fill[4],
    f32 out[4]
);

// Draws the quads made by AppendTextQuads onto an RGBA8 image (straight alpha blend) exactly as the GPU pass does, for tests and
// tools that have no GPU. Quads must be axis aligned (they always are). `rgba` is width x height x 4 bytes and is blended into.
void RasterizeTextQuads
(
    const MsdfAtlas& atlas,
    const TextStyle& style,
    const std::vector<TextVertex>& vertices,
    u32 width,
    u32 height,
    u8* rgba
);
}  // namespace ui
