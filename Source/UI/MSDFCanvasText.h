// Source/UI/MSDFCanvasText.h
// Dear ImGui adapter of the MSDF text (UI/MsdfText.h): adds the glyph quads of a string to an ImDrawList, between two draw callbacks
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
//
// Batching: AddMsdfText draws one string at once (two callbacks and a draw command each). A widget that draws many strings queues
// them instead (QueueMSDFText into an MSDFTextBatch) and calls FlushMSDFTextBatch where the text has to be on
// top: one begin callback and one draw per font, one end callback for all of them.

#pragma once

#include <vector>

#include "imgui.h"

#include "Core/BasicTypes.h"
#include "UI/MsdfText.h"

namespace ui
{
	struct MsdfTextBackend
	{
		const MsdfAtlas* m_Atlas = nullptr;
		ImTextureID m_AtlasTexture = 0;
		// switch to the MSDF shader; receives this backend as UserCallbackData
		ImDrawCallback m_BeginCallback = nullptr;
		ImDrawCallback m_EndCallback = nullptr; // back to the default shader
		// the host's own state for its callbacks (they get this backend as UserCallbackData)
		void* m_HostData = nullptr;
		// outline and shadow of everything drawn through this backend (the host's callback reads it)
		TextStyle m_Style;
		// reused vertex storage, so drawing a string allocates nothing once warm
		mutable std::vector<TextVertex> m_Scratch;
	};

	// Draw states (texture + callbacks) one batch holds before it must be flushed. Fonts whose backends share a texture and callbacks
	// share one run: the editor packs regular, bold and monospace into one sheet, so a whole layer's text is ONE run.
	inline constexpr u32 MSDF_TEXT_BATCH_MAX_FONTS = 4;

	// The queue of glyph quads that FlushMSDFTextBatch draws in one go: QueueMSDFText adds a string's clipped quads to the run of its
	// font. Without it every string is its own draw between two shader-switch callbacks: a draw command and an SDL render-state
	// change per string (2026-12-14, stress scene: 4,315 draw commands on the canvas). Plain data a widget's state can own; the
	// vectors keep their capacity between frames, so a warm batch allocates nothing.
	struct MSDFTextBatch
	{
		// the first backend of each run (what its begin callback receives), in the order of the first string
		const MsdfTextBackend* m_Backends[MSDF_TEXT_BATCH_MAX_FONTS] = {};
		// the run of each font: 4 vertices per glyph (indices 0 1 2 0 2 3), already cut at their clip rectangles
		std::vector<TextVertex> m_Vertices[MSDF_TEXT_BATCH_MAX_FONTS];
		u32 m_FontCount = 0;
	};

	// True when nothing is queued.
	bool IsMSDFTextBatchEmpty(const MSDFTextBatch& batch);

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

	// Adds the quads of `text` (placed and clipped like AddMsdfText) to the run of `backend` in `batch`; nothing is drawn yet.
	// False when the batch already holds MSDF_TEXT_BATCH_MAX_FONTS other fonts: flush it, then queue again.
	bool QueueMSDFText
	(
		MSDFTextBatch& batch,
		const MsdfTextBackend& backend,
		f32 lineHeight,
		ImVec2 position,
		u32 color,
		const char* text,
		const ImVec4* clip
	);

	// Draws everything queued: per run its begin callback, then its glyphs in one draw command (split only where 16-bit indices
	// run out; never with 32-bit ones); after the last run one end callback. Empties the batch (keeping its memory)
	// and returns the number of glyphs drawn.
	u32 FlushMSDFTextBatch(MSDFTextBatch& batch, ImDrawList* drawList);
} // namespace ui
