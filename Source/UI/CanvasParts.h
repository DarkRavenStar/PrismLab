// Source/UI/CanvasParts.h
// What the parts of the node canvas share: the painter of a frame, the state of one DrawCanvas call and the functions one part
// calls in another. Internal to the canvas: other code uses UI/Canvas.h.

#pragma once

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <vector>

#include "imgui.h"

#include "UI/Canvas.h"
#include "UI/MSDFCanvasText.h"
#include "UI/Theme.h"

namespace ui
{
	inline constexpr f32 LINK_HOVER_DISTANCE = 7.0f;
	// Wheel steps one press of the zoom-in or zoom-out button applies, about the canvas centre.
	inline constexpr f32 ZOOM_BUTTON_STEPS = 3.0f;
	// Bytes of a label that DrawClippedText shortens with an ellipsis; a longer label is cut here first.
	inline constexpr size_t MAX_SHORTENED_TEXT_BYTES = 255;

	inline ImVec2 ToImVec2(core::Vec2 vector)
	{
		return ImVec2(vector.x, vector.y);
	}

	inline core::Vec2 FromImVec2(ImVec2 v)
	{
		return core::Vec2{ .x = v.x, .y = v.y };
	}

	// A screen size written for UI scale 1 (pixels), at the view's scale (View::m_PixelScale, UI/Theme.h UIScale).
	inline f32 ScaledPixels(const View& view, f32 pixels)
	{
		return pixels * view.m_PixelScale;
	}

	// Pixel font size for a world size at the current zoom, rounded to half pixels so glyph bakes stay bounded.
	inline f32 FontPixelSize(f32 worldSize, f32 zoom)
	{
		return std::max(std::round(worldSize * zoom * 2.0f) * 0.5f, 1.0f);
	}

	struct Painter
	{
		ImDrawList* m_DrawList = nullptr;
		CanvasState* m_State = nullptr;
		const GraphView* m_Graph = nullptr;
		const Fonts* m_Fonts = nullptr;
		core::Vec2 m_Origin;
		f32 m_Zoom = 1.0f;
		Rect m_VisibleWorldRect; // world rectangle on screen
		f32 m_TimeSeconds = 0.0f;
		ImVec2 m_MousePosition;
		mutable const char* m_ClippedTextTooltip = nullptr;
		// MSDF text waits here until FlushText (null: each string is drawn at once)
		MSDFTextBatch* m_TextBatch = nullptr;
		// screen rectangles of the shapes whose text is in m_TextBatch
		RectOverlapGrid* m_QueuedTextOwners = nullptr;
		// strike-through lines waiting for the text flush (null: drawn at once)
		std::vector<StrikeLine>* m_PendingStrikes = nullptr;
		// screen rectangle of queued text that sticks out of its card (grown by IncludeTextBounds, taken by EndTextOwner)
		mutable Rect m_ProtrudingTextBounds
		{
			.min = core::Vec2{ FLT_MAX, FLT_MAX },
			.max = core::Vec2{ -FLT_MAX, -FLT_MAX },
		};
		// type of the dragged link, INVALID_INDEX when no link is being dragged
		u32 m_DraggedLinkType = INVALID_INDEX;
		bool m_IsLinkFromOutput = true;
		// below CANVAS_LOD_LOW_ZOOM: simplified cards and links (see Canvas.h)
		bool m_IsLowZoomLod = false;
		// GPU-driven chrome (CanvasGPU.h): the grid, card bodies, sockets and links are drawn by callbacks from the tables of m_GpuScene
		CanvasGPUScene* m_GpuScene = nullptr;
		const CanvasGPUHost* m_GpuOptions = nullptr;
		// screen rectangles (grown by a socket's reach) of the cards of the open GPU batch
		RectOverlapGrid* m_GpuOwners = nullptr;
		mutable u32 m_GpuBatchCommand = INVALID_INDEX; // command of the open batch, INVALID_INDEX when none
		mutable u32 m_GpuBatchFirst = 0;
		mutable u32 m_GpuBatchEnd = 0;

		bool IsGPU() const
		{
			return m_GpuScene != nullptr;
		}

		// Adds a callback command that runs `command` on the GPU at this point of the draw order; returns its index.
		u32 AddGPUCommand(const CanvasGPUCommand& command) const;

		// Cards [first, first + count) are drawn by the open batch; opens one at card `index` when none is open.
		void ExtendGPUBatch(u32 index) const
		{
			if (m_GpuBatchCommand == INVALID_INDEX)
			{
				m_GpuBatchFirst = index;
				m_GpuBatchCommand = AddGPUCommand(CanvasGPUCommand{ .m_Type = CanvasGPUCommandType::NODES, .m_First = index });
			}

			m_GpuBatchEnd = index + 1;
		}

		// Ends the open batch: the cards (and their pins) it covers are final, a later card starts a new command.
		void CloseGPUBatch() const;

		ImVec2 ToScreen(core::Vec2 world) const
		{
			return ToImVec2(WorldToScreen(m_State->m_View, m_Origin, world));
		}

		f32 ToScreenLength(f32 world) const
		{
			return world * m_Zoom;
		}

		// A screen size written for UI scale 1, at this canvas's scale.
		f32 Px(f32 pixels) const
		{
			return ScaledPixels(m_State->m_View, pixels);
		}

		// The MSDF backend that draws `font` (null: use ImGui's bitmap glyphs). Its glyphs are exact at any size, so no size rounding.
		const MSDFTextBackend* MSDFFor(ImFont* font) const
		{
			const MSDFTextBackend* backend = nullptr;

			if (font == m_Fonts->m_Regular)
			{
				backend = m_Fonts->m_MSDFRegular;
			}
			else if (font == m_Fonts->m_Bold)
			{
				backend = m_Fonts->m_MSDFBold;
			}
			else if (font == m_Fonts->m_Monospace)
			{
				backend = m_Fonts->m_MSDFMonospace;
			}

			// LayOutText reads *backend->m_Atlas, so a backend without an atlas cannot be used.
			const bool isUsable = backend != nullptr &&
				backend->m_Atlas != nullptr &&
				backend->m_BeginCallback != nullptr &&
				backend->m_EndCallback != nullptr;

			return isUsable ? backend : nullptr;
		}

		// Draws the queued MSDF text (on top of everything drawn so far) and forgets its owners. The open GPU batch is drawn where it
		// began, below this text, so it ends here: a later card over the text starts a new batch.
		void FlushText() const;

		// A one-pixel line over text queued earlier: drawn after the next text flush (at once when text is not batched).
		void StrikeThrough(ImVec2 from, ImVec2 to, u32 color) const;

		// Call before drawing a shape that covers the screen rectangle `a`-`b`: flushes the queued text first when the shape
		// would otherwise be drawn over text that belongs below it.
		void BeginTextOccluder(ImVec2 a, ImVec2 b) const;

		// Call for queued text that may lie outside the shape's own rectangle: EndTextOwner files the union with the shape.
		void IncludeTextBounds(ImVec2 a, ImVec2 b) const
		{
			m_ProtrudingTextBounds.min.x = std::min(m_ProtrudingTextBounds.min.x, a.x);
			m_ProtrudingTextBounds.min.y = std::min(m_ProtrudingTextBounds.min.y, a.y);
			m_ProtrudingTextBounds.max.x = std::max(m_ProtrudingTextBounds.max.x, b.x);
			m_ProtrudingTextBounds.max.y = std::max(m_ProtrudingTextBounds.max.y, b.y);
		}

		// Call after queuing the text of a shape that covers `a`-`b` (and any IncludeTextBounds): a later shape over it flushes
		// the text first.
		void EndTextOwner(ImVec2 a, ImVec2 b) const;

		void DrawText(ImFont* font, f32 worldSize, ImVec2 position, u32 color, const char* text, const ImVec4* clip = nullptr)
			const;

		f32 TextWidth(ImFont* font, f32 worldSize, const char* text) const
		{
			if (const MSDFTextBackend* msdf = MSDFFor(font))
			{
				return MSDFTextWidth(*msdf, std::max(worldSize * m_Zoom, 1.0f), text);
			}

			return font->CalcTextSizeA(FontPixelSize(worldSize, m_Zoom), FLT_MAX, 0.0f, text).x;
		}

		void DrawClippedText
		(
			ImFont* font,
			f32 worldSize,
			ImVec2 position,
			u32 color,
			const char* text,
			const ImVec4& clip,
			bool isHovered
		) const;
	};

	// The rectangle a frame is drawn at. A selected frame moves with the running drag, which reaches the document only when it
	// ends. It is shifted by m_LayoutDelta like the laid-out cards, so frame and cards also stay together in the image drawn at
	// the release, before the document has moved them.
	inline Rect ShownFrameRect(const CanvasState& canvasState, const FrameRow& frame, u32 frameIndex)
	{
		Rect worldRect = MakeRect(frame.m_Position, frame.m_Size);

		if (canvasState.m_IsFrameSelected[frameIndex])
		{
			worldRect.min = worldRect.min + canvasState.m_LayoutDelta;
			worldRect.max = worldRect.max + canvasState.m_LayoutDelta;
		}

		return worldRect;
	}

	// Types whose fields hold a number that is dragged and typed (a vector has one field per component).
	inline bool IsNumberType(SocketType type)
	{
		return type == SocketType::FLOAT || type == SocketType::INT || type == SocketType::VECTOR;
	}

	struct OverlayRects
	{
		Rect m_Minimap;
		Rect m_ZoomInButton;
		Rect m_ZoomOutButton;
		Rect m_FitButton;
	};

	// State of one DrawCanvas call shared by its input and draw phases.
	struct CanvasFrame
	{
		CanvasFrame(CanvasState& state, const GraphView& graph, const CanvasOptions& options, CanvasEvents& events, ImGuiIO& io)
			: m_State(state)
			, m_Graph(graph)
			, m_Options(options)
			, m_Events(events)
			, m_Io(io)
		{
		}

		CanvasState& m_State;
		const GraphView& m_Graph;
		const CanvasOptions& m_Options;
		CanvasEvents& m_Events;
		ImGuiIO& m_Io;
		ImVec2 m_Origin;
		ImVec2 m_Size;
		core::Vec2 m_MouseScreen;
		core::Vec2 m_MouseWorld;
		OverlayRects m_Overlays{};
		bool m_Hovered = false;
		bool m_IsHoveredBelowPopup = false;
		bool m_IsFocused = false;
		bool m_IsOverMinimap = false;
		bool m_IsOverZoomIn = false;
		bool m_IsOverZoomOut = false;
		bool m_IsOverFitButton = false;
		bool m_IsOverOverlay = false;
		bool m_IsIdle = false;
		bool m_IsCancelRequested = false;
		bool m_IsDragCancelled = false;
		bool m_IsSpaceHeld = false;
		bool m_IsLeftPressed = false;
		bool m_IsLeftDoubleClicked = false;
		bool m_IsLeftButtonDown = false;
	};

	// Cards (CanvasCards.cpp).

	// Draws the cards and reroutes inside the visible rectangle and counts them.
	void DrawNodeCards(const CanvasFrame& frame, const Painter& painter);

	// Links (CanvasLinks.cpp).

	void DrawLinks(const Painter& painter, CanvasState& canvasState);

	u32 FindHoveredLink(const Painter& painter, CanvasState& canvasState, core::Vec2 mouseWorld);

	// The live link that follows the cursor while a link is dragged.
	void DrawLiveLink(const CanvasFrame& frame, const Painter& painter);

	// Minimap, buttons and status pill (CanvasOverlay.cpp).

	OverlayRects ComputeOverlayRects(const CanvasState& canvasState, const CanvasOptions& options);

	// The world rectangle the minimap shows when no minimap drag holds it still.
	Rect MinimapShownWorld(const CanvasState& canvasState, const Rect& viewWorld);

	void DrawMinimap
	(
		const Painter& painter,
		const CanvasState& canvasState,
		const OverlayRects& overlays,
		core::Vec2 canvasSize
	);

	// A drag on the minimap: centres the view on the cursor.
	void UpdateMinimapDrag(CanvasFrame& frame);

	// The status pill and the zoom and fit buttons.
	void DrawOverlayButtons(const CanvasFrame& frame, const Painter& painter);

	// Mouse and keys, in the order DrawCanvas calls them; the popup of a value comes last (CanvasInput.cpp).

	// Reads the mouse position and which overlay (minimap or a button) it is over.
	void ComputeOverlayHits(CanvasFrame& frame);

	// Pans and zooms from the wheel and a touchpad, pans at the canvas edge, and bounds the view.
	void ApplyWheelNavigation(CanvasFrame& frame);

	// Reads the cursor's world position and whether no drag blocks hover.
	void ComputePointerWorld(CanvasFrame& frame);

	// Finds the socket, node, value field, frame and link under the cursor.
	void UpdateHover(CanvasFrame& frame, const Painter& painter);

	// Decides whether a drag is cancelled (a request, Escape or a right click) and cancels it.
	void UpdateDragCancel(CanvasFrame& frame);

	// Mouse presses over the canvas: starts a pan, a link, a value edit, a move or a box select.
	void HandleMousePress(CanvasFrame& frame);

	// Presses that arrive while a popup blocks hover: a box select on empty canvas, or a right-button drag.
	void HandlePressUnderPopup(CanvasFrame& frame);

	// Updates the running drag, and finishes it when its button is released.
	void UpdateDrag(CanvasFrame& frame);

	// Keyboard shortcuts, while the canvas has focus and no text is being typed.
	void HandleKeys(CanvasFrame& frame);

	// The popup of a typed input or a colour picker, under its field. It closes when the edit ends, and a click outside
	// it ends the edit, keeping what was typed.
	void DrawValuePopup(CanvasState& canvasState, const GraphView& graphView, CanvasEvents& events);
} // namespace ui
