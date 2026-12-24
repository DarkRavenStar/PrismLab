// Source/Editor/ViewportSlot.h
// The "Viewport" dock panel slot: where the renderer shows its result and where it receives input.
//
// USAGE (renderer side, once per frame, after DrawWorkspace of the previous frame and before the next one):
//   editor::ViewportSlot& slot = editor::GetViewport(workspace);
//   resize your render target when slot.m_PanelWidth / m_PanelHeight changed (pixels, already DPI scaled);
//   render into it; then publish:  slot.m_Texture = (u64)myTexture; slot.m_Width = w; slot.m_Height = h;
//   read slot.m_Input for camera control (orbit, pan, zoom) from the same frame the panel was drawn; the material
//   preview does that with ControlPreviewView.
// The panel draws the texture scaled to fit (aspect kept, letterboxed) with its top-left at uv (0,0). With m_Texture == 0 it
// draws a placeholder sphere, so the editor looks right without a renderer.
// m_Texture is the active ImGui backend's ImTextureID: an SDL_Texture* with the SDL_Renderer backend; the SDL GPU backend's
// binding replaces it when the renderer moves there (the slot only carries the 64-bit value and does not own it).
// OWNER: editor workspace (this file, Workspace.cpp). The renderer owns the texture behind m_Texture.

#pragma once

#include "Core/BasicTypes.h"
#include "Render/CameraControls.h"
#include "Render/MaterialCompile.h"
#include "UI/CanvasMath.h"

namespace editor
{
	// Radians the preview shape turns per pixel of drag in the Viewport panel.
	inline constexpr f32 PREVIEW_YAW_PER_PIXEL = 0.01f;

	// Mouse state over the panel, in panel pixels (top-left of the drawn image = (0, 0)); valid when m_IsHovered.
	struct ViewportInput
	{
		bool m_IsHovered = false; // the cursor is over the panel
		bool m_IsFocused = false; // the panel window has keyboard focus
		ui::Vec2 m_MousePosition; // cursor position inside the panel
		ui::Vec2 m_MouseDelta; // cursor movement since the last frame
		f32 m_WheelNotches = 0.0f; // wheel notches this frame (positive = away from the user)
		// left, right, middle button held, and the press began inside the panel
		bool m_IsButtonDown[3] = {};
		bool m_WasButtonPressed[3] = {}; // went down this frame inside the panel
		bool m_WasButtonReleased[3] = {}; // went up this frame
		// the left button was pressed twice in quick succession inside the panel
		bool m_WasDoubleClicked = false;
	};

	struct ViewportSlot
	{
		// Written by the renderer.
		u64 m_TextureId = 0; // ImTextureID, 0 = none (placeholder)
		u32 m_Width = 0; // size of the texture in pixels
		u32 m_Height = 0;
		render::MaterialProgramState m_MaterialProgramState = render::MaterialProgramState::EMPTY;
		bool m_HasMaterialPipeline = false;
		bool m_IsStressPicture = false; // the picture is the stress scene, not the document's material

		// Optional lines drawn over the picture (a renderer statistics overlay); empty = none. Written by the renderer's host.
		char m_OverlayText[320] = {};

		// Written by the editor each frame.
		u32 m_PanelWidth = 0; // size the renderer should render at, pixels
		u32 m_PanelHeight = 0;
		ui::Vec2 m_PanelOrigin; // screen position of the panel image area (top-left)
		ViewportInput m_Input;
	};

	// How the material preview is looked at: the turn of the shape and the camera. The default is the resting view.
	struct PreviewView
	{
		f32 m_Yaw = 0.0f; // radians the shape is turned
		render::PreviewCamera m_Camera;
	};

	// One frame of mouse input over the material preview of `shape`: a double click goes back to the resting view, a left
	// drag turns the shape and tilts the view, the wheel zooms, a middle drag pans. The frame of a press is left out of a
	// drag: its pointer movement happened before the button went down (a touch jumps to the finger). The movement, the
	// wheel and the double click are used up: a hidden panel keeps the input of its last frame, which must not act again.
	inline void ControlPreviewView(PreviewView& view, render::MeshShape shape, ViewportInput& input)
	{
		if (input.m_WasDoubleClicked)
		{
			view = {};
		}

		if (input.m_IsButtonDown[0] && !input.m_WasButtonPressed[0])
		{
			view.m_Yaw += input.m_MouseDelta.x * PREVIEW_YAW_PER_PIXEL;
			render::TiltPreviewCamera(view.m_Camera, render::PreviewRestingEye(shape), input.m_MouseDelta.y);
		}

		render::ZoomPreviewCamera(view.m_Camera, input.m_WheelNotches); // zero while not hovered

		if (input.m_IsButtonDown[2] && !input.m_WasButtonPressed[2])
		{
			render::PanPreviewCamera(view.m_Camera, input.m_MouseDelta.x, input.m_MouseDelta.y);
		}

		input.m_MouseDelta = {};
		input.m_WheelNotches = 0.0f;
		input.m_WasDoubleClicked = false;
	}
} // namespace editor
