// source/editor/ViewportSlot.h
// The "Viewport" dock panel slot: where the renderer shows its result and where it receives input.
//
// USAGE (renderer side, once per frame, after DrawWorkspace of the previous frame and before the next one):
//   editor::ViewportSlot& slot = editor::GetViewport(workspace);
//   resize your render target when slot.m_PanelWidth / m_PanelHeight changed (pixels, already DPI scaled);
//   render into it; then publish:  slot.m_Texture = (u64)myTexture; slot.m_Width = w; slot.m_Height = h;
//   read slot.m_Input for camera control (orbit, pan, zoom) from the same frame the panel was drawn.
// The panel draws the texture scaled to fit (aspect kept, letterboxed) with its top-left at uv (0,0). With m_Texture == 0 it
// draws a placeholder sphere, so the editor looks right without a renderer.
// m_Texture is the active ImGui backend's ImTextureID: an SDL_Texture* with the SDL_Renderer backend; the SDL GPU backend's
// binding replaces it when the renderer moves there (the slot only carries the 64-bit value and does not own it).
// OWNER: editor workspace (this file, Workspace.cpp). The renderer owns the texture behind m_Texture.
#pragma once

#include "core/BasicTypes.h"
#include "ui/CanvasMath.h"

namespace editor
{
// Mouse state over the panel, in panel pixels (top-left of the drawn image = (0, 0)); valid when m_Hovered.
struct ViewportInput
{
    bool m_IsHovered = false;  // the cursor is over the panel
    bool m_IsFocused = false;  // the panel window has keyboard focus
    ui::Vec2 m_MousePosition;  // cursor position inside the panel
    ui::Vec2 m_MouseDelta;  // cursor movement since the last frame
    f32 m_WheelNotches = 0.0f;  // wheel notches this frame (positive = away from the user)
    bool m_IsButtonDown[3] = {};  // left, right, middle button held, and the press began inside the panel
    bool m_WasButtonPressed[3] = {};  // went down this frame inside the panel
    bool m_WasButtonReleased[3] = {};  // went up this frame
};

struct ViewportSlot
{
    // Written by the renderer.
    u64 m_TextureId = 0;  // ImTextureID, 0 = none (placeholder)
    u32 m_Width = 0;  // size of the texture in pixels
    u32 m_Height = 0;

    // Optional lines drawn over the picture (a renderer statistics overlay); empty = none. Written by the renderer's host.
    char m_OverlayText[320] = {};

    // Written by the editor each frame.
    u32 m_PanelWidth = 0;  // size the renderer should render at, pixels
    u32 m_PanelHeight = 0;
    ui::Vec2 m_PanelOrigin;  // screen position of the panel image area (top-left)
    ViewportInput m_Input;
};
}  // namespace editor
