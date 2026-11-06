// engine/ui/include/ui/MsdfCanvasText.h
// Dear ImGui adapter of the MSDF text (ui/MsdfText.h): adds the glyph quads of a string to an ImDrawList, between two draw callbacks
// that the host uses to switch the renderer to the MSDF fragment shader and back. The atlas texture is the host's: it uploads
// MsdfAtlas::m_Pixels once as a linear RGBA8 texture (not sRGB) and gives its ImTextureID here.
//
// Sizes follow Dear ImGui: a "font size" is the height of one line (ascent plus descent), the same number that ImDrawList::AddText takes,
// so MSDF text replaces AddText at the same position and size.
//
// Host side (editor): the two callbacks. For the SDL renderer on its GPU driver they call SDL_SetGPURenderState with a render state
// whose fragment shader is MsdfText.hlsl's PSMsdfText (SDL_CreateGPURenderState) and SDL_SetGPURenderState(renderer, nullptr)
// to go back; the uniform data is BuildTextUniforms(atlas, style). On any other renderer leave the backend null: text then
// falls back to ImGui's own bitmap fonts.
#pragma once

#include <vector>

#include <core/BasicTypes.h>
#include <imgui.h>
#include <ui/MsdfText.h>

namespace ui
{
struct MsdfTextBackend
{
    const MsdfAtlas* m_Atlas = nullptr;
    ImTextureID m_AtlasTexture = 0;
    ImDrawCallback m_BeginCallback = nullptr;  // switch to the MSDF shader; receives this backend as UserCallbackData
    ImDrawCallback m_EndCallback = nullptr;  // back to the default shader
    void* m_HostData = nullptr;  // the host's own state for its callbacks (they get this backend as UserCallbackData)
    TextStyle m_Style;  // outline and shadow of everything drawn through this backend (the host's callback reads it)
    mutable std::vector<TextVertex>
        m_Scratch;  // reused vertex storage, so drawing a string allocates nothing once warm
};

// Pixels per em for a line height in pixels (ImGui's font size).
f32 PixelsPerEmForLineHeight(const MsdfAtlas& atlas, f32 lineHeight);

// Advance width of `text` in pixels at ImGui font size `lineHeight`.
f32 MsdfTextWidth(const MsdfTextBackend& backend, f32 lineHeight, const char* text);

// Draws `text` with its top-left at `position` like ImDrawList::AddText. `clip` (optional, x0 y0 x1 y1) cuts glyphs at that rectangle.
void AddMsdfText
(
    ImDrawList* drawList,
    const MsdfTextBackend& backend,
    f32 lineHeight,
    ImVec2 position,
    u32 color,
    const char* text,
    const ImVec4* clip
);
}  // namespace ui
