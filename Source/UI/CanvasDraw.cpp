// Source/UI/CanvasDraw.cpp
// DrawCanvas: input handling and ImDrawList drawing of the node canvas (grid, frames, links, cards, overlays).
// Draw order (layers, each one a section of DrawCanvasLayers): background and grid; frame chrome; frame text; links; card chrome;
// card text; bypassed titles' strike-through lines; live link, selection box, hint, overlay buttons and minimap with their text.
// MSDF text is queued (CanvasState::m_TextBatch) and drawn in one batch per layer (Painter::FlushText), so a layer's text is one
// begin callback, one draw and one end callback: after the frames, after the cards, and after the overlays. A layer splits earlier
// only when a shape about to be drawn overlaps a shape whose text is still queued (RectOverlapGrid), so the order on screen stays exact.

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "imgui.h"

#include "Core/Assert.h"
#include "Profile/Profile.h"
#include "UI/Canvas.h"
#include "UI/CanvasGPUBuild.h"
#include "UI/MSDFCanvasText.h"
#include "UI/RectOverlapGrid.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/ValueDrag.h"
#include "UI/WidgetTable.h"

namespace
{
	// screen pixels of one wheel notch of a two-finger scroll
	constexpr f32 TOUCHPAD_PAN_PIXELS_PER_NOTCH = 40.0f;
	constexpr f32 PI = 3.14159265f;
	constexpr f32 GRID_MIN_SCREEN_SPACING = ui::CANVAS_GRID_MIN_SCREEN_SPACING;
	constexpr u32 GRID_MAJOR_INTERVAL = ui::CANVAS_GRID_MAJOR_INTERVAL;
	// More than a screen holds at GRID_MIN_SCREEN_SPACING; it ends the grid loops for any view.
	constexpr u32 MAX_GRID_DOTS_PER_AXIS = 1024;
	constexpr f32 CLICK_THRESHOLD_PIXELS = 4.0f;
	constexpr f32 LINK_WIDTH = ui::CANVAS_LINK_WIDTH;
	constexpr f32 LINK_HOVER_DISTANCE = 7.0f;
	// Wheel steps one press of the zoom-in or zoom-out button applies, about the canvas centre.
	constexpr f32 ZOOM_BUTTON_STEPS = 3.0f;
	constexpr f32 PERCENT_PER_ZOOM = 100.0f;
	constexpr size_t MAX_TOOLTIP_BYTES = 128;
	// Extra reach of the link cells, in pixels: covers the rounding of the world to screen round trip, so a cell never misses a link the
	// exact test would take.
	constexpr f32 LINK_GRID_SLACK_PIXELS = 2.0f;
	constexpr u32 LINK_HOVER_SEGMENTS = 20;
	constexpr u32 LINK_ALPHA = ui::CANVAS_LINK_ALPHA;
	// pixels an outline adds to the width of a marked link
	constexpr f32 SELECTED_LINK_OUTLINE_WIDTH = ui::CANVAS_SELECTED_LINK_OUTLINE_WIDTH;
	constexpr f32 MINIMAP_WIDTH = 210.0f;
	constexpr f32 MINIMAP_HEIGHT = 140.0f;
	constexpr f32 MINIMAP_ROUNDING = 8.0f;
	constexpr f32 MINIMAP_WORLD_PADDING = 30.0f; // world units around what the minimap shows
	constexpr f32 OVERLAY_MARGIN = 12.0f;
	constexpr f32 ZOOM_BUTTON_SIZE = 28.0f;
	constexpr f32 OVERLAY_BUTTON_ROUNDING = 7.0f; // pixels
	constexpr f32 OVERLAY_ICON_HALF_SIZE = 5.0f; // half the plus / minus sign, pixels
	constexpr f32 OVERLAY_ICON_THICKNESS = 1.6f;
	constexpr f32 FIT_BRACKET_HALF_SIZE = 6.0f; // the fit icon's corner brackets, pixels
	constexpr f32 FIT_BRACKET_LENGTH = 3.5f;
	// pixels between two zoom buttons; twice that to the minimap
	constexpr f32 ZOOM_BUTTON_GAP = 4.0f;
	constexpr f32 STATUS_FONT_SIZE = 12.0f; // pixels, at UI scale 1
	constexpr f32 STATUS_PADDING_X = 12.0f; // pixels around the status text
	constexpr f32 STATUS_PADDING_Y = 6.0f;
	constexpr f32 STATUS_ROUNDING = 10.0f;
	constexpr u32 MINIMAP_NODE_BUDGET = 1500;
	constexpr f32 TITLE_FONT_SIZE = 15.0f;
	constexpr f32 EMPTY_HINT_FONT_SIZE = 15.0f; // screen pixels at UI scale 1
	constexpr f32 LABEL_FONT_SIZE = 14.0f;
	constexpr f32 FRAME_TITLE_FONT_SIZE = 16.0f;
	constexpr f32 VALUE_FONT_SIZE = 12.5f;
	constexpr f32 BADGE_FONT_SIZE = 10.0f;
	constexpr f32 SNAP_STEP = ui::GRID_SPACING * 0.5f;
	constexpr const char* VALUE_POPUP_NAME = "##canvas_value";
	constexpr f32 VALUE_INPUT_WIDTH = 110.0f; // pixels
	constexpr f32 VALUE_PICKER_WIDTH = 220.0f; // pixels
	// a socket is hit within at least this many screen pixels of its centre, however far the view is zoomed out
	constexpr f32 MIN_SOCKET_HIT_PIXELS = 9.0f;
	// World units a card's drawing reaches past its rectangle (glow 6, shadow 8, a glowing socket's ring 9.5); also the margin
	// of the visibility test.
	constexpr f32 CARD_DRAW_REACH = 12.0f;
	// Bytes of a label that DrawClippedText shortens with an ellipsis; a longer label is cut here first.
	constexpr size_t MAX_SHORTENED_TEXT_BYTES = 255;
	constexpr char ELLIPSIS[] = "...";
	// A zoomed-out title (CANVAS_ZOOMED_OUT_TITLE_PIXELS): pixels kept free at the card's sides, line pitch in font sizes,
	// and the most lines it wraps over.
	constexpr f32 ZOOMED_OUT_TITLE_PADDING = 2.0f;
	constexpr f32 ZOOMED_OUT_TITLE_LINE_SPACING = 1.1f;
	constexpr u32 ZOOMED_OUT_TITLE_MAX_LINES = 4;

	ImVec2 ToImVec2(core::Vec2 vector)
	{
		return ImVec2(vector.x, vector.y);
	}

	core::Vec2 FromImVec2(ImVec2 v)
	{
		return core::Vec2{ .x = v.x, .y = v.y };
	}

	// A screen size written for UI scale 1 (pixels), at the view's scale (View::m_PixelScale, UI/Theme.h UIScale).
	f32 ScaledPixels(const ui::View& view, f32 pixels)
	{
		return pixels * view.m_PixelScale;
	}

	// Pixel font size for a world size at the current zoom, rounded to half pixels so glyph bakes stay bounded.
	f32 FontPixelSize(f32 worldSize, f32 zoom)
	{
		return std::max(std::round(worldSize * zoom * 2.0f) * 0.5f, 1.0f);
	}

	struct Painter
	{
		ImDrawList* m_DrawList = nullptr;
		ui::CanvasState* m_State = nullptr;
		const ui::GraphView* m_Graph = nullptr;
		const ui::Fonts* m_Fonts = nullptr;
		core::Vec2 m_Origin;
		f32 m_Zoom = 1.0f;
		ui::Rect m_VisibleWorldRect; // world rectangle on screen
		f32 m_TimeSeconds = 0.0f;
		ImVec2 m_MousePosition;
		mutable const char* m_ClippedTextTooltip = nullptr;
		// MSDF text waits here until FlushText (null: each string is drawn at once)
		ui::MSDFTextBatch* m_TextBatch = nullptr;
		// screen rectangles of the shapes whose text is in m_TextBatch
		ui::RectOverlapGrid* m_QueuedTextOwners = nullptr;
		// strike-through lines waiting for the text flush (null: drawn at once)
		std::vector<ui::StrikeLine>* m_PendingStrikes = nullptr;
		// screen rectangle of queued text that sticks out of its card (grown by IncludeTextBounds, taken by EndTextOwner)
		mutable ui::Rect m_ProtrudingTextBounds
		{
			.min = core::Vec2{ FLT_MAX, FLT_MAX },
			.max = core::Vec2{ -FLT_MAX, -FLT_MAX },
		};
		// type of the dragged link, INVALID_INDEX when no link is being dragged
		u32 m_DraggedLinkType = ui::INVALID_INDEX;
		bool m_IsLinkFromOutput = true;
		// below CANVAS_LOD_LOW_ZOOM: simplified cards and links (see Canvas.h)
		bool m_IsLowZoomLod = false;
		// GPU-driven chrome (CanvasGPU.h): the grid, card bodies, sockets and links are drawn by callbacks from the tables of m_GpuScene
		ui::CanvasGPUScene* m_GpuScene = nullptr;
		const ui::CanvasGPUHost* m_GpuOptions = nullptr;
		// screen rectangles (grown by a socket's reach) of the cards of the open GPU batch
		ui::RectOverlapGrid* m_GpuOwners = nullptr;
		mutable u32 m_GpuBatchCommand = ui::INVALID_INDEX; // command of the open batch, INVALID_INDEX when none
		mutable u32 m_GpuBatchFirst = 0;
		mutable u32 m_GpuBatchEnd = 0;

		bool IsGPU() const
		{
			return m_GpuScene != nullptr;
		}

		// Adds a callback command that runs `command` on the GPU at this point of the draw order; returns its index.
		u32 AddGPUCommand(const ui::CanvasGPUCommand& command) const
		{
			const u32 index = static_cast<u32>(m_GpuScene->m_Commands.size());
			m_GpuScene->m_Commands.push_back(command);
			ui::CanvasGPUCallbackData data
			{
				.m_Scene = m_GpuScene,
				.m_Context = m_GpuOptions->m_Context,
				.m_CommandIndex = index,
			};

			m_DrawList->AddCallback(m_GpuOptions->m_DrawCallback, &data, sizeof data);
			m_DrawList->AddCallback(ImDrawCallback_ResetRenderState, nullptr, 0);

			return index;
		}

		// Cards [first, first + count) are drawn by the open batch; opens one at card `index` when none is open.
		void ExtendGPUBatch(u32 index) const
		{
			if (m_GpuBatchCommand == ui::INVALID_INDEX)
			{
				m_GpuBatchFirst = index;
				m_GpuBatchCommand =
					AddGPUCommand(ui::CanvasGPUCommand{ .m_Type = ui::CanvasGPUCommandType::NODES, .m_First = index });
			}

			m_GpuBatchEnd = index + 1;
		}

		// Ends the open batch: the cards (and their pins) it covers are final, a later card starts a new command.
		void CloseGPUBatch() const
		{
			if (m_GpuOwners != nullptr)
			{
				ui::ResetRectOverlapGrid(*m_GpuOwners);
			}

			if (m_GpuBatchCommand == ui::INVALID_INDEX)
			{
				return;
			}

			const ui::CanvasGPUTable<ui::NodeGPU>& nodes = m_GpuScene->m_Nodes;
			ui::CanvasGPUCommand& command = m_GpuScene->m_Commands[m_GpuBatchCommand];
			const ui::NodeGPU& last = nodes.m_Records[m_GpuBatchEnd - 1];
			command.m_Count = m_GpuBatchEnd - m_GpuBatchFirst;
			command.m_FirstPin = nodes.m_Records[m_GpuBatchFirst].m_FirstPin;
			command.m_PinCount = last.m_FirstPin + last.m_PinCount - command.m_FirstPin;
			m_GpuBatchCommand = ui::INVALID_INDEX;
		}

		ImVec2 ToScreen(core::Vec2 world) const
		{
			return ToImVec2(ui::WorldToScreen(m_State->m_View, m_Origin, world));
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
		const ui::MSDFTextBackend* MSDFFor(ImFont* font) const
		{
			const ui::MSDFTextBackend* backend = nullptr;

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

			// LayOutText reads *backend->m_Atlas, so a backend without an atlas is no backend.
			const bool isUsable = backend != nullptr && backend->m_Atlas != nullptr && backend->m_BeginCallback != nullptr &&
				backend->m_EndCallback != nullptr;

			return isUsable ? backend : nullptr;
		}

		// Draws the queued MSDF text (on top of everything drawn so far) and forgets its owners. The open GPU batch is drawn where it
		// began, below this text, so it ends here: a later card over the text starts a new batch.
		void FlushText() const
		{
			if (m_TextBatch != nullptr)
			{
				CloseGPUBatch();
				ui::FlushMSDFTextBatch(*m_TextBatch, m_DrawList);
				ui::ResetRectOverlapGrid(*m_QueuedTextOwners);

				// the strike-through layer: over the text that was just drawn
				for (const ui::StrikeLine& line : *m_PendingStrikes)
				{
					m_DrawList->AddLine(line.m_From, line.m_To, line.m_Color, 1.0f);
				}

				m_PendingStrikes->clear();
			}
		}

		// A one-pixel line over text queued earlier: drawn after the next text flush (at once when text is not batched).
		void StrikeThrough(ImVec2 from, ImVec2 to, u32 color) const
		{
			if (m_TextBatch == nullptr)
			{
				m_DrawList->AddLine(from, to, color, 1.0f);

				return;
			}

			m_PendingStrikes->push_back(ui::StrikeLine
			{
				.m_From = from,
				.m_To = to,
				.m_Color = color,
			});
		}

		// Call before drawing a shape that covers the screen rectangle `a`-`b`: flushes the queued text first when the shape
		// would otherwise be drawn over text that belongs below it.
		void BeginTextOccluder(ImVec2 a, ImVec2 b) const
		{
			const ui::Rect shape{ .min = FromImVec2(a), .max = FromImVec2(b) };

			bool isTextOverlapped = false;

			if (m_TextBatch != nullptr)
			{
				isTextOverlapped = ui::DoesRectOverlapGrid(*m_QueuedTextOwners, shape);
			}

			if (isTextOverlapped)
			{
				FlushText();
			}

			// a card over cards of the open GPU batch: their contents must come before it, so the batch ends here. The card's shadow
			// and glow reach past its body and are drawn with the batch, so they count: they must not land on an earlier card's pin.
			constexpr f32 CARD_SHADOW_REACH = 8.0f; // world units: the contact shadow's lowest edge
			const ui::Rect reached = ui::ExpandRect(shape, ToScreenLength(CARD_SHADOW_REACH));

			bool isBatchOverlapped = false;

			if (m_GpuOwners != nullptr)
			{
				isBatchOverlapped = ui::DoesRectOverlapGrid(*m_GpuOwners, reached);
			}

			if (isBatchOverlapped)
			{
				CloseGPUBatch();
			}
		}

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
		void EndTextOwner(ImVec2 a, ImVec2 b) const
		{
			IncludeTextBounds(a, b);
			const ui::Rect owner = m_ProtrudingTextBounds;
			m_ProtrudingTextBounds = ui::Rect{ .min = core::Vec2{ FLT_MAX, FLT_MAX }, .max = core::Vec2{ -FLT_MAX, -FLT_MAX } };

			bool wasTextOwnerAdded = true;

			if (m_TextBatch != nullptr)
			{
				wasTextOwnerAdded = ui::AddRectToGrid(*m_QueuedTextOwners, owner);
			}

			if (!wasTextOwnerAdded)
			{
				FlushText(); // the grid is full: draw what is queued now
			}

			if (m_GpuOwners != nullptr)
			{
				constexpr f32 PIN_REACH = 10.0f; // a pin sticks out of its card's edge
				const f32 reach = ToScreenLength(PIN_REACH);
				const ui::Rect reached = ui::ExpandRect(owner, reach);

				if (!ui::AddRectToGrid(*m_GpuOwners, reached))
				{
					CloseGPUBatch(); // the grid is full
				}
			}
		}

		void DrawText(ImFont* font, f32 worldSize, ImVec2 position, u32 color, const char* text, const ImVec4* clip = nullptr)
			const
		{
			if (const ui::MSDFTextBackend* msdf = MSDFFor(font))
			{
				const f32 lineHeight = std::max(worldSize * m_Zoom, 1.0f);

				if (m_TextBatch == nullptr)
				{
					ui::AddMSDFText(m_DrawList, *msdf, lineHeight, position, color, text, clip);

					return;
				}

				if (!ui::QueueMSDFText(*m_TextBatch, *msdf, lineHeight, position, color, text, clip))
				{
					FlushText(); // more fonts than a batch holds
					ui::QueueMSDFText(*m_TextBatch, *msdf, lineHeight, position, color, text, clip);
				}

				return;
			}

			m_DrawList->AddText(font, FontPixelSize(worldSize, m_Zoom), position, color, text, nullptr, 0.0f, clip);
		}

		f32 TextWidth(ImFont* font, f32 worldSize, const char* text) const
		{
			if (const ui::MSDFTextBackend* msdf = MSDFFor(font))
			{
				return ui::MSDFTextWidth(*msdf, std::max(worldSize * m_Zoom, 1.0f), text);
			}

			return font->CalcTextSizeA(FontPixelSize(worldSize, m_Zoom), FLT_MAX, 0.0f, text).x;
		}

		void DrawClippedText(
			ImFont* font,
			f32 worldSize,
			ImVec2 position,
			u32 color,
			const char* text,
			const ImVec4& clip,
			bool isHovered
		) const
		{
			const f32 availableWidth = std::max(clip.z - position.x, 0.0f);

			if (TextWidth(font, worldSize, text) <= availableWidth)
			{
				DrawText(font, worldSize, position, color, text, &clip);

				return;
			}

			const f32 hoverTop = std::max(position.y, clip.y);
			const f32 hoverBottom = std::min(position.y + FontPixelSize(worldSize, m_Zoom), clip.w);

			if (isHovered && m_MousePosition.x >= position.x && m_MousePosition.x < clip.z &&
				m_MousePosition.y >= hoverTop &&
				m_MousePosition.y < hoverBottom)
			{
				m_ClippedTextTooltip = text;
			}

			// The longest prefix (whole UTF-8 characters, shorter than the text) that fits with the ellipsis, by binary search
			// over the character count: no heap and O(log n) measurements. Nothing fits: the ellipsis alone.
			const size_t length = ui::UTF8PrefixLength(text, MAX_SHORTENED_TEXT_BYTES);
			u16 characterStarts[MAX_SHORTENED_TEXT_BYTES + 1];
			u32 characterCount = 0;

			for (size_t i = 0; i < length; ++i)
			{
				if ((static_cast<u8>(text[i]) & 0xc0) != 0x80)
				{
					characterStarts[characterCount++] = static_cast<u16>(i);
				}
			}

			characterStarts[characterCount] = static_cast<u16>(length);
			const bool isCut = text[length] != '\0';
			char shortened[MAX_SHORTENED_TEXT_BYTES + sizeof ELLIPSIS];
			const auto writeCandidate = [&](u32 characters)
			{
				const size_t bytes = characterStarts[characters];
				std::memcpy(shortened, text, bytes);
				std::memcpy(shortened + bytes, ELLIPSIS, sizeof ELLIPSIS);
			};

			u32 low = 0;
			u32 high = isCut ? characterCount : (characterCount > 0 ? characterCount - 1 : 0);

			while (low < high)
			{
				const u32 middle = (low + high + 1) / 2;
				writeCandidate(middle);

				if (TextWidth(font, worldSize, shortened) <= availableWidth)
				{
					low = middle;
				}
				else
				{
					high = middle - 1;
				}
			}

			writeCandidate(low);
			DrawText(font, worldSize, position, color, shortened, &clip);
		}
	};

	// Splits a cubic at t = 0.5 (de Casteljau) for the two-colour link gradient.
	void SplitBezier(const ui::Bezier& curve, ui::Bezier& left, ui::Bezier& right)
	{
		const auto midpoint = [](core::Vec2 a, core::Vec2 b)
		{
			return (a + b) * 0.5f;
		};

		const core::Vec2 p01 = midpoint(curve.p0, curve.p1);
		const core::Vec2 p12 = midpoint(curve.p1, curve.p2);
		const core::Vec2 p23 = midpoint(curve.p2, curve.p3);
		const core::Vec2 p012 = midpoint(p01, p12);
		const core::Vec2 p123 = midpoint(p12, p23);
		const core::Vec2 center = midpoint(p012, p123);
		left =
		{
			.p0 = curve.p0,
			.p1 = p01,
			.p2 = p012,
			.p3 = center,
		};

		right =
		{
			.p0 = center,
			.p1 = p123,
			.p2 = p23,
			.p3 = curve.p3,
		};
	}

	// segmentCount 0: Dear ImGui picks the tessellation from the curve's size.
	void StrokeBezier(const Painter& painter, const ui::Bezier& c, u32 color, f32 width, u32 segmentCount = 0)
	{
		painter.m_DrawList->AddBezierCubic
		(
			ToImVec2(c.p0),
			ToImVec2(c.p1),
			ToImVec2(c.p2),
			ToImVec2(c.p3),
			color,
			width,
			static_cast<int>(segmentCount)
		);
	}

	// How many of the positions start, start + spacing, ... lie up to `end`, at most MAX_GRID_DOTS_PER_AXIS.
	u32 GridDotCount(f32 start, f32 end, f32 spacing)
	{
		const f32 count = std::floor((end - start) / spacing) + 1.0f;

		return static_cast<u32>(std::clamp(count, 0.0f, static_cast<f32>(MAX_GRID_DOTS_PER_AXIS)));
	}

	// One column or row of grid dots: its screen position (snapped to a pixel centre) and whether it is a major line. A dot's position and
	// major test depend on its column and its row alone (the view is a scale and a shift), so they are made once per column and per row
	// instead of once per dot.
	struct GridLine
	{
		f32 m_Screen = 0.0f;
		bool m_IsMajor = false;
	};

	struct GridDotStyle
	{
		u32 m_MinorColor = 0;
		u32 m_MajorColor = 0;
		f32 m_MinorHalfSize = 0.9f;
		f32 m_MajorHalfSize = 1.3f;
	};

	bool IsGridMajor(f32 position, f32 spacing, i32 majorStep)
	{
		return static_cast<i32>(std::lround(position / spacing)) % majorStep == 0;
	}

	// One row of dots. AddRectFilled, not PrimRect: the dots lie on pixel centres with a half size of 0.9 / 1.3 px, so Dear ImGui draws them
	// anti-aliased (a fringe around the rectangle: 8 vertices and 18 indices a dot), and that look is kept. Writing those triangles is
	// most of the cost of the grid (about 13 ns a dot, measured: copying a recorded dot's triangles instead was slower).
	void WriteGridRow(
		ImDrawList& drawList,
		const GridLine& row,
		const GridLine* columns,
		u32 columnCount,
		const GridDotStyle& style
	)
	{
		for (u32 column = 0; column < columnCount; ++column)
		{
			const bool isMajor = row.m_IsMajor && columns[column].m_IsMajor;
			const f32 halfSize = isMajor ? style.m_MajorHalfSize : style.m_MinorHalfSize;
			const f32 x = columns[column].m_Screen;
			drawList.AddRectFilled
			(
				ImVec2(x - halfSize, row.m_Screen - halfSize),
				ImVec2(x + halfSize, row.m_Screen + halfSize),
				isMajor ? style.m_MajorColor : style.m_MinorColor
			);
		}
	}

	void DrawGrid(const Painter& painter)
	{
		PROFILE_ZONE("ui.grid");

		if (painter.IsGPU())
		{
			if (painter.m_GpuScene->m_View.m_ShowsGrid != 0)
			{
				painter.AddGPUCommand(ui::CanvasGPUCommand{ .m_Type = ui::CanvasGPUCommandType::GRID });
			}

			return;
		}

		f32 spacing = ui::GRID_SPACING;
		u32 majorEvery = GRID_MAJOR_INTERVAL;

		while (spacing * painter.m_Zoom < painter.Px(GRID_MIN_SCREEN_SPACING))
		{
			spacing *= 2.0f;
			majorEvery = std::max(majorEvery / 2, 1u);
		}

		const ui::Rect& visible = painter.m_VisibleWorldRect;

		const bool isSpacingFinite = std::isfinite(spacing);
		const bool isMinXFinite = std::isfinite(visible.min.x);
		const bool isMinYFinite = std::isfinite(visible.min.y);
		const bool isMaxXFinite = std::isfinite(visible.max.x);
		const bool isMaxYFinite = std::isfinite(visible.max.y);

		if (!isSpacingFinite || !isMinXFinite || !isMinYFinite || !isMaxXFinite || !isMaxYFinite)
		{
			return;
		}

		const f32 startX = std::floor(visible.min.x / spacing) * spacing;
		const f32 startY = std::floor(visible.min.y / spacing) * spacing;
		// Counted loops: far from the origin a step can be too small to change an f32 position.
		const u32 columnCount = GridDotCount(startX, visible.max.x, spacing);
		const u32 rowCount = GridDotCount(startY, visible.max.y, spacing);
		GridDotStyle style;
		style.m_MinorColor = ui::ThemeColor(ui::ColorRole::CANVAS_DOT);
		style.m_MajorColor = ui::ThemeColor(ui::ColorRole::CANVAS_DOT_MAJOR);

		if ((style.m_MinorColor & IM_COL32_A_MASK) == 0 &&
			(style.m_MajorColor & IM_COL32_A_MASK) == 0)
		{
			return;
		}

		GridLine columns[MAX_GRID_DOTS_PER_AXIS];
		GridLine rows[MAX_GRID_DOTS_PER_AXIS];
		const i32 majorStep = static_cast<i32>(majorEvery);

		for (u32 column = 0; column < columnCount; ++column)
		{
			const f32 x = startX + static_cast<f32>(column) * spacing;
			columns[column].m_Screen = std::floor(painter.ToScreen({ .x = x, .y = startY }).x) + 0.5f;
			columns[column].m_IsMajor = IsGridMajor(x, spacing, majorStep);
		}

		for (u32 row = 0; row < rowCount; ++row)
		{
			const f32 y = startY + static_cast<f32>(row) * spacing;
			rows[row].m_Screen = std::floor(painter.ToScreen({ .x = startX, .y = y }).y) + 0.5f;
			rows[row].m_IsMajor = IsGridMajor(y, spacing, majorStep);
		}

		for (u32 row = 0; row < rowCount; ++row)
		{
			WriteGridRow(*painter.m_DrawList, rows[row], columns, columnCount, style);
		}
	}

	// Where a frame is drawn: a selected one follows the drag, which reaches the document only when it ends. It stands where
	// its cards were laid out, also in the picture of the release, when the drag is over and the cards are not back yet.
	ui::Rect ShownFrameRect(const ui::CanvasState& canvasState, const ui::FrameRow& frame, u32 frameIndex)
	{
		ui::Rect worldRect = ui::MakeRect(frame.m_Position, frame.m_Size);

		if (canvasState.m_IsFrameSelected[frameIndex])
		{
			worldRect.min = worldRect.min + canvasState.m_LayoutDelta;
			worldRect.max = worldRect.max + canvasState.m_LayoutDelta;
		}

		return worldRect;
	}

	void DrawFrames(const Painter& painter)
	{
		PROFILE_ZONE("ui.frames");
		const ui::CanvasState& canvasState = *painter.m_State;
		const ui::GraphView& graphView = *painter.m_Graph;

		for (u32 frameIndex = 0; frameIndex < graphView.m_Frames.size(); ++frameIndex)
		{
			const ui::FrameRow& frame = graphView.m_Frames[frameIndex];
			const ui::Rect worldRect = ShownFrameRect(canvasState, frame, frameIndex);

			if (!ui::DoRectsOverlap(worldRect, painter.m_VisibleWorldRect))
			{
				continue;
			}

			const ImVec2 topLeft = painter.ToScreen(worldRect.min);
			const ImVec2 bottomRight = painter.ToScreen(worldRect.max);
			painter.BeginTextOccluder(topLeft, bottomRight);
			const u32 frameColor = ui::FrameColor(frame.m_NestingDepth);
			const f32 rounding = painter.ToScreenLength(10.0f);
			const bool isSelected = canvasState.m_IsFrameSelected[frameIndex];
			painter.m_DrawList->AddRectFilled(topLeft, bottomRight, ui::WithAlpha(frameColor, 30), rounding);

			const f32 headerHeight = painter.ToScreenLength(ui::FRAME_HEADER_HEIGHT);
			painter.m_DrawList->AddRectFilled
			(
				topLeft,
				ImVec2(bottomRight.x, topLeft.y + headerHeight),
				ui::WithAlpha(frameColor, 70),
				rounding,
				ImDrawFlags_RoundCornersTop
			);

			painter.m_DrawList->AddRect
			(
				topLeft,
				bottomRight,
				isSelected ? ui::ThemeColor(ui::ColorRole::SELECTION) : ui::WithAlpha(frameColor, 150),
				rounding,
				0,
				isSelected ? 2.0f : 1.0f
			);

			const ImVec4 clip(topLeft.x, topLeft.y, bottomRight.x - painter.ToScreenLength(8.0f), topLeft.y + headerHeight);

			painter.DrawClippedText
			(
				painter.m_Fonts->m_Bold,
				FRAME_TITLE_FONT_SIZE,
				ImVec2
				(
					topLeft.x + painter.ToScreenLength(12.0f),
					topLeft.y + headerHeight * 0.5f - FontPixelSize(FRAME_TITLE_FONT_SIZE, painter.m_Zoom) * 0.5f
				),
				ui::MixColors(ui::ThemeColor(ui::ColorRole::TEXT), frameColor, 0.25f),
				frame.m_Title,
				clip,
				canvasState.m_HoveredFrame == frameIndex
			);

			painter.EndTextOwner(topLeft, ImVec2(bottomRight.x, topLeft.y + headerHeight));
		}

		painter.FlushText(); // frame titles stay under the links
	}

	void DrawSocketShape(
		const Painter& painter,
		ImVec2 center,
		f32 radius,
		const ui::SocketRow& socket,
		bool isHovered,
		bool isDimmed
	)
	{
		u32 fillColor = ui::SocketColor(socket.m_Type);

		if (isDimmed)
		{
			fillColor = ui::WithAlpha(fillColor, 70);
		}

		const f32 scaledRadius = isHovered ? radius * 1.35f : radius;
		const u32 ringColor = ui::WithAlpha(ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND), isDimmed ? 90 : 255);

		switch (socket.m_Shape)
		{
			case ui::SocketShape::DIAMOND:
			case ui::SocketShape::DIAMOND_DOT:
			{
				const f32 halfDiagonal = scaledRadius * 1.3f;
				const f32 ringHalfDiagonal = halfDiagonal + painter.ToScreenLength(1.5f);
				painter.m_DrawList->AddQuadFilled
				(
					ImVec2(center.x, center.y - ringHalfDiagonal),
					ImVec2(center.x + ringHalfDiagonal, center.y),
					ImVec2(center.x, center.y + ringHalfDiagonal),
					ImVec2(center.x - ringHalfDiagonal, center.y),
					ringColor
				);

				painter.m_DrawList->AddQuadFilled
				(
					ImVec2(center.x, center.y - halfDiagonal),
					ImVec2(center.x + halfDiagonal, center.y),
					ImVec2(center.x, center.y + halfDiagonal),
					ImVec2(center.x - halfDiagonal, center.y),
					fillColor
				);

				if (socket.m_Shape == ui::SocketShape::DIAMOND_DOT)
				{
					painter.m_DrawList->AddCircleFilled(center, scaledRadius * 0.38f, ringColor, 8);
				}

				break;
			}
			case ui::SocketShape::SQUARE:
			{
				const f32 halfSize = scaledRadius * 0.95f;
				const f32 ringHalfSize = halfSize + painter.ToScreenLength(1.5f);
				painter.m_DrawList->AddRectFilled
				(
					ImVec2(center.x - ringHalfSize, center.y - ringHalfSize),
					ImVec2(center.x + ringHalfSize, center.y + ringHalfSize),
					ringColor,
					painter.ToScreenLength(3.0f)
				);

				painter.m_DrawList->AddRectFilled
				(
					ImVec2(center.x - halfSize, center.y - halfSize),
					ImVec2(center.x + halfSize, center.y + halfSize),
					fillColor,
					painter.ToScreenLength(2.0f)
				);

				break;
			}
			case ui::SocketShape::CIRCLE:
			default:
				painter.m_DrawList->AddCircleFilled(center, scaledRadius + painter.ToScreenLength(1.5f), ringColor, 16);

				painter.m_DrawList->AddCircleFilled(center, scaledRadius, fillColor, 16);
				break;
		}
	}

	// A colour swatch inside the value field.
	void DrawColorValueField(const Painter& painter, ImVec2 topLeft, ImVec2 bottomRight, const ui::SocketRow& socket)
	{
		const ImVec2 innerTopLeft(topLeft.x + painter.ToScreenLength(2.0f), topLeft.y + painter.ToScreenLength(2.0f));

		const ImVec2 innerBottomRight
		(
			bottomRight.x - painter.ToScreenLength(2.0f),
			bottomRight.y - painter.ToScreenLength(2.0f)
		);

		painter.m_DrawList
			->AddRectFilled(innerTopLeft, innerBottomRight, ui::PackDisplayColor(socket.m_Color), painter.ToScreenLength(4.0f));

		painter.m_DrawList->AddRectFilled
		(
			ImVec2(innerTopLeft.x, innerTopLeft.y + (innerBottomRight.y - innerTopLeft.y) * 0.55f),
			innerBottomRight,
			ui::WithAlpha(ui::PACKED_BLACK, 36),
			painter.ToScreenLength(4.0f),
			ImDrawFlags_RoundCornersBottom
		);
	}

	// A checkbox with its On/Off label inside the value field.
	void DrawBoolValueField(const Painter& painter, ImVec2 topLeft, ImVec2 bottomRight, const ui::SocketRow& socket)
	{
		const f32 centerY = (topLeft.y + bottomRight.y) * 0.5f;
		const f32 boxSize = (bottomRight.y - topLeft.y) * 0.62f;
		const ImVec2 boxTopLeft(topLeft.x + painter.ToScreenLength(8.0f), centerY - boxSize * 0.5f);

		const ImVec2 boxBottomRight(boxTopLeft.x + boxSize, centerY + boxSize * 0.5f);
		const bool isOn = socket.m_Value > 0.5f;
		painter.m_DrawList->AddRectFilled
		(
			boxTopLeft,
			boxBottomRight,
			isOn ? ui::ThemeColor(ui::ColorRole::ACCENT) : ui::ThemeColor(ui::ColorRole::WIDGET_BACKGROUND),
			painter.ToScreenLength(3.0f)
		);

		if (isOn)
		{
			const std::array<ImVec2, 3> checkmarkPoints =
			{
				ImVec2(boxTopLeft.x + boxSize * 0.2f, centerY),
				ImVec2(boxTopLeft.x + boxSize * 0.43f, boxBottomRight.y - boxSize * 0.25f),
				ImVec2(boxBottomRight.x - boxSize * 0.18f, boxTopLeft.y + boxSize * 0.25f),
			};

			painter.m_DrawList->AddPolyline
			(
				checkmarkPoints.data(),
				3,
				ui::ThemeColor(ui::ColorRole::SELECTION),
				0,
				painter.ToScreenLength(1.6f)
			);
		}

		painter.DrawText
		(
			painter.m_Fonts->m_Regular,
			VALUE_FONT_SIZE,
			ImVec2
			(
				boxBottomRight.x + painter.ToScreenLength(6.0f),
				centerY - FontPixelSize(VALUE_FONT_SIZE, painter.m_Zoom) * 0.5f
			),
			ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
			isOn ? "On" : "Off"
		);
	}

	// The component's name at the left, its value at the right.
	void DrawVectorValueField(
		const Painter& painter,
		ImVec2 topLeft,
		ImVec2 bottomRight,
		const ui::SocketRow& socket,
		u32 component
	)
	{
		if (component >= ui::ComponentCountOf(socket))
		{
			return;
		}

		char text[32];
		const f32 textTop = (topLeft.y + bottomRight.y) * 0.5f - FontPixelSize(VALUE_FONT_SIZE, painter.m_Zoom) * 0.5f;
		painter.DrawText
		(
			painter.m_Fonts->m_Regular,
			VALUE_FONT_SIZE,
			ImVec2(topLeft.x + painter.ToScreenLength(8.0f), textTop),
			ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
			ui::VECTOR_COMPONENT_NAMES[component]
		);

		ui::FormatFieldNumber(text, sizeof(text), ui::SocketComponent(socket, component));

		const f32 textWidth = painter.TextWidth(painter.m_Fonts->m_Monospace, VALUE_FONT_SIZE, text);

		painter.DrawText
		(
			painter.m_Fonts->m_Monospace,
			VALUE_FONT_SIZE,
			ImVec2(bottomRight.x - painter.ToScreenLength(8.0f) - textWidth, textTop),
			ui::ThemeColor(ui::ColorRole::TEXT),
			text
		);
	}

	// A fill bar for values in 0..1 and the centred number.
	void DrawNumberValueField(
		const Painter& painter,
		ImVec2 topLeft,
		ImVec2 bottomRight,
		const ui::SocketRow& socket,
		f32 rounding
	)
	{
		char text[32];
		const f32 fillFraction = std::clamp(socket.m_Value, 0.0f, 1.0f);

		if (socket.m_Type != ui::SocketType::INT && socket.m_Value >= 0.0f && socket.m_Value <= 1.0f)
		{
			painter.m_DrawList->AddRectFilled
			(
				topLeft,
				ImVec2(topLeft.x + (bottomRight.x - topLeft.x) * fillFraction, bottomRight.y),
				ui::WithAlpha(ui::ThemeColor(ui::ColorRole::ACCENT), 120),
				rounding
			);
		}

		if (socket.m_Type == ui::SocketType::INT)
		{
			std::snprintf(text, sizeof(text), "%d", ui::SocketValueToInteger(socket.m_Value));
		}
		else
		{
			ui::FormatFieldNumber(text, sizeof(text), socket.m_Value);
		}

		const f32 textWidth = painter.TextWidth(painter.m_Fonts->m_Monospace, VALUE_FONT_SIZE, text);

		painter.DrawText
		(
			painter.m_Fonts->m_Monospace,
			VALUE_FONT_SIZE,
			ImVec2
			(
				(topLeft.x + bottomRight.x) * 0.5f - textWidth * 0.5f,
				(topLeft.y + bottomRight.y) * 0.5f - FontPixelSize(VALUE_FONT_SIZE, painter.m_Zoom) * 0.5f
			),
			ui::ThemeColor(ui::ColorRole::TEXT),
			text
		);
	}

	// One inline value field of an unlinked input (`component` picks the field of a vector); highlighted while hovered or
	// edited.
	void DrawValueField(
		const Painter& painter,
		ImVec2 topLeft,
		ImVec2 bottomRight,
		const ui::SocketRow& socket,
		u32 component,
		bool isHighlighted
	)
	{
		const f32 rounding = painter.ToScreenLength(5.0f);
		painter.m_DrawList->AddRectFilled(topLeft, bottomRight, ui::ThemeColor(ui::ColorRole::NODE_FIELD), rounding);

		switch (socket.m_Type)
		{
			case ui::SocketType::COLOR: DrawColorValueField(painter, topLeft, bottomRight, socket); break;
			case ui::SocketType::BOOL: DrawBoolValueField(painter, topLeft, bottomRight, socket); break;
			case ui::SocketType::VECTOR: DrawVectorValueField(painter, topLeft, bottomRight, socket, component); break;
			case ui::SocketType::STRING:
			case ui::SocketType::SHADER:
			case ui::SocketType::TEXTURE:
			case ui::SocketType::UNKNOWN: break;
			default: DrawNumberValueField(painter, topLeft, bottomRight, socket, rounding); break;
		}

		if (isHighlighted)
		{
			painter.m_DrawList->AddRect(topLeft, bottomRight, ui::ThemeColor(ui::ColorRole::ACCENT_HOVERED), rounding, 0, 1.5f);
		}
	}

	// The edge number `index` of a row of cells that starts at `start`, on a whole pixel. Two cells then share an edge exactly:
	// between two pixels both would only half cover the pixel at their edge, and the background would show as a line.
	f32 CellEdge(f32 start, f32 cellSize, u32 index)
	{
		return std::round(start + cellSize * static_cast<f32>(index));
	}

	// A square thumbnail centred in the tile, one rectangle per sample.
	void DrawPreviewPixels(const Painter& painter, ImVec2 ia, ImVec2 ib, const ui::NodeRow& node)
	{
		const f32 side = std::min(ib.x - ia.x, ib.y - ia.y);
		const f32 x0 = (ia.x + ib.x) * 0.5f - side * 0.5f;
		const f32 y0 = ia.y;
		const f32 cellSize = side / static_cast<f32>(node.m_PreviewResolution);

		f32 top = CellEdge(y0, cellSize, 0);

		for (u32 y = 0; y < node.m_PreviewResolution; ++y)
		{
			const f32 bottom = CellEdge(y0, cellSize, y + 1);
			f32 left = CellEdge(x0, cellSize, 0);

			for (u32 x = 0; x < node.m_PreviewResolution; ++x)
			{
				const f32 right = CellEdge(x0, cellSize, x + 1);

				painter.m_DrawList->AddRectFilled
				(
					ImVec2(left, top),
					ImVec2(right, bottom),
					node.m_PreviewPixels[y * node.m_PreviewResolution + x]
				);

				left = right;
			}

			top = bottom;
		}

		painter.m_DrawList
			->AddRect(ImVec2(x0, y0), ImVec2(x0 + side, y0 + side), ui::WithAlpha(ui::PACKED_BLACK, 90), 0.0f, 0, 1.0f);
	}

	// A lit sphere of `baseColor`.
	void DrawPreviewSphere(const Painter& painter, ImVec2 ia, ImVec2 ib, u32 baseColor)
	{
		const ImVec2 center((ia.x + ib.x) * 0.5f, (ia.y + ib.y) * 0.5f);
		const f32 sphereRadius = (ib.y - ia.y) * 0.44f;
		painter.m_DrawList->AddCircleFilled(center, sphereRadius, ui::ScaleBrightness(baseColor, 0.55f), 40);

		painter.m_DrawList->AddCircleFilled
		(
			ImVec2(center.x - sphereRadius * 0.12f, center.y - sphereRadius * 0.14f),
			sphereRadius * 0.86f,
			baseColor,
			36
		);

		painter.m_DrawList->AddCircleFilled
		(
			ImVec2(center.x - sphereRadius * 0.30f, center.y - sphereRadius * 0.34f),
			sphereRadius * 0.42f,
			ui::MixColors(baseColor, ui::PACKED_WHITE, 0.38f),
			24
		);

		painter.m_DrawList->AddCircleFilled
		(
			ImVec2(center.x - sphereRadius * 0.38f, center.y - sphereRadius * 0.44f),
			sphereRadius * 0.14f,
			ui::WithAlpha(ui::PACKED_WHITE, 190),
			12
		);
	}

	// A grid of hashed brightness cells of `baseColor`, stable per `seed`.
	void DrawPreviewNoise(const Painter& painter, ImVec2 ia, ImVec2 ib, u32 baseColor, u32 seed)
	{
		constexpr u32 NOISE_COLUMN_COUNT = 16;
		constexpr u32 NOISE_ROW_COUNT = 6;
		const f32 cellWidth = (ib.x - ia.x) / static_cast<f32>(NOISE_COLUMN_COUNT);
		const f32 cellHeight = (ib.y - ia.y) / static_cast<f32>(NOISE_ROW_COUNT);

		f32 top = CellEdge(ia.y, cellHeight, 0);

		for (u32 row = 0; row < NOISE_ROW_COUNT; ++row)
		{
			const f32 bottom = CellEdge(ia.y, cellHeight, row + 1);
			f32 left = CellEdge(ia.x, cellWidth, 0);

			for (u32 column = 0; column < NOISE_COLUMN_COUNT; ++column)
			{
				u32 hash = (column * 73856093u) ^ (row * 19349663u) ^ (seed * 83492791u);
				hash ^= hash >> 13;
				hash *= 0x5bd1e995u;
				const f32 brightness = 0.45f + 0.8f * static_cast<f32>(hash & 0xffu) / 255.0f;
				const f32 right = CellEdge(ia.x, cellWidth, column + 1);

				painter.m_DrawList
					->AddRectFilled(ImVec2(left, top), ImVec2(right, bottom), ui::ScaleBrightness(baseColor, brightness));

				left = right;
			}

			top = bottom;
		}
	}

	// Thumbnail of a node's own result: a gradient tile, a noise tile for textures, a lit sphere for shaders.
	void DrawPreview(const Painter& painter, ImVec2 a, ImVec2 b, const ui::NodeRow& node, u32 seed)
	{
		const u32 baseColor = ui::PackColor(node.m_PreviewColor);
		const f32 rounding = painter.ToScreenLength(5.0f);
		painter.m_DrawList->AddRectFilled(a, b, ui::ThemeColor(ui::ColorRole::NODE_FIELD), rounding);
		const ImVec2 ia(a.x + painter.ToScreenLength(1.0f), a.y + painter.ToScreenLength(1.0f));
		const ImVec2 ib(b.x - painter.ToScreenLength(1.0f), b.y - painter.ToScreenLength(1.0f));

		if (node.m_PreviewPixels && node.m_PreviewResolution > 0 && !(node.m_Flags & ui::NODE_PREVIEW_SPHERE))
		{
			DrawPreviewPixels(painter, ia, ib, node);

			return;
		}

		if (node.m_Category == ui::NodeCategory::SHADER || (node.m_Flags & ui::NODE_PREVIEW_SPHERE))
		{
			DrawPreviewSphere(painter, ia, ib, baseColor);

			return;
		}

		if (node.m_Category == ui::NodeCategory::TEXTURE)
		{
			DrawPreviewNoise(painter, ia, ib, baseColor, seed);

			return;
		}

		painter.m_DrawList->AddRectFilledMultiColor
		(
			ia,
			ib,
			ui::ScaleBrightness(baseColor, 1.3f),
			ui::ScaleBrightness(baseColor, 1.0f),
			ui::ScaleBrightness(baseColor, 0.55f),
			ui::MixColors(baseColor, ui::PACKED_BLACK, 0.35f)
		);
	}

	// Screen geometry and state flags of one card, computed once per DrawCard.
	struct CardLayout
	{
		ImVec2 m_A; // top-left corner
		ImVec2 m_B; // bottom-right corner
		f32 m_Rounding = 0.0f;
		f32 m_HeaderHeight = 0.0f;
		f32 m_CenterY = 0.0f; // middle of the header
		bool m_IsSelected = false;
		bool m_IsHovered = false;
		bool m_IsBypassed = false;
		bool m_IsCollapsed = false;
	};

	// Colour and width of a card's outline.
	struct CardOutline
	{
		u32 m_Color = 0;
		f32 m_Width = 1.0f;
	};

	// Whether a socket is dimmed or glows while a link is dragged.
	struct SocketLinkHighlight
	{
		bool m_IsDimmed = false;
		bool m_IsGlowing = false;
	};

	// The screen geometry and flags of the card at `nodeIndex`.
	CardLayout MakeCardLayout(const Painter& painter, u32 nodeIndex)
	{
		const ui::CanvasState& canvasState = *painter.m_State;
		const ui::NodeRow& node = painter.m_Graph->m_Nodes[nodeIndex];
		const ui::Rect& wr = canvasState.m_NodeLayouts[nodeIndex].m_Rect;
		CardLayout card;
		card.m_A = painter.ToScreen(wr.min);
		card.m_B = painter.ToScreen(wr.max);
		card.m_IsSelected = canvasState.m_IsNodeSelected[nodeIndex];
		card.m_IsHovered = canvasState.m_HoveredNode == nodeIndex;
		card.m_IsBypassed = (node.m_Flags & ui::NODE_BYPASSED) != 0;
		card.m_IsCollapsed = (node.m_Flags & ui::NODE_COLLAPSED) != 0;
		card.m_Rounding = painter.ToScreenLength(ui::NODE_ROUNDING);
		card.m_HeaderHeight = painter.ToScreenLength(ui::NODE_HEADER_HEIGHT);
		card.m_CenterY = card.m_A.y + card.m_HeaderHeight * 0.5f;

		return card;
	}

	// Outline colour by priority: selected, error, active, search match, hover, normal.
	CardOutline PickCardOutline(const ui::NodeRow& node, const CardLayout& card)
	{
		const ui::NodeOutline outline = ui::PickNodeOutline(node, card.m_IsSelected, card.m_IsHovered);

		return CardOutline{ .m_Color = outline.m_Color, .m_Width = outline.m_Width };
	}

	// The two drop shadows under a card.
	void DrawCardShadow(const Painter& painter, const CardLayout& card)
	{
		const ImVec2 a = card.m_A;
		const ImVec2 b = card.m_B;
		const f32 rounding = card.m_Rounding;
		const f32 shadowUnit = painter.ToScreenLength(1.0f);
		painter.m_DrawList->AddRectFilled
		(
			ImVec2(a.x - shadowUnit * 3.0f, a.y - shadowUnit),
			ImVec2(b.x + shadowUnit * 3.0f, b.y + shadowUnit * 8.0f),
			ui::WithAlpha(ui::PACKED_BLACK, 26),
			rounding + shadowUnit * 4.0f
		);

		painter.m_DrawList->AddRectFilled
		(
			ImVec2(a.x + shadowUnit, a.y + shadowUnit * 3.0f),
			ImVec2(b.x + shadowUnit, b.y + shadowUnit * 5.0f),
			ui::ThemeColor(ui::ColorRole::NODE_SHADOW),
			rounding
		);
	}

	// The glow of a selected card: two growing translucent outlines.
	void DrawCardGlow(const Painter& painter, const CardLayout& card)
	{
		const ImVec2 a = card.m_A;
		const ImVec2 b = card.m_B;
		const f32 rounding = card.m_Rounding;
		const u32 glowColor = ui::ThemeColor(ui::ColorRole::ACCENT);
		painter.m_DrawList->AddRect
		(
			ImVec2(a.x - painter.ToScreenLength(3.0f), a.y - painter.ToScreenLength(3.0f)),
			ImVec2(b.x + painter.ToScreenLength(3.0f), b.y + painter.ToScreenLength(3.0f)),
			ui::WithAlpha(glowColor, 70),
			rounding + painter.ToScreenLength(3.0f),
			0,
			2.0f
		);

		painter.m_DrawList->AddRect
		(
			ImVec2(a.x - painter.ToScreenLength(6.0f), a.y - painter.ToScreenLength(6.0f)),
			ImVec2(b.x + painter.ToScreenLength(6.0f), b.y + painter.ToScreenLength(6.0f)),
			ui::WithAlpha(glowColor, 30),
			rounding + painter.ToScreenLength(6.0f),
			0,
			2.0f
		);
	}

	// The card body, its coloured header with the depth lines, and the outline.
	void DrawCardBody(const Painter& painter, const CardLayout& card, const ui::NodeRow& node, const CardOutline& outline)
	{
		const ImVec2 a = card.m_A;
		const ImVec2 b = card.m_B;
		const f32 rounding = card.m_Rounding;
		const f32 headerH = card.m_HeaderHeight;
		const bool isBypassed = card.m_IsBypassed;
		const bool isCollapsed = card.m_IsCollapsed;
		const u32 categoryColor = ui::NodeCategoryColor(node.m_Category);
		painter.m_DrawList->AddRectFilled
		(
			a,
			b,
			isBypassed ? ui::ThemeColor(ui::ColorRole::NODE_BODY_DISABLED)
				: ui::ThemeColor(ui::ColorRole::NODE_BODY),
			rounding
		);

		const u32 headerColor = ui::WithAlpha(ui::ScaleBrightness(categoryColor, 0.9f), isBypassed ? 110 : 255);

		painter.m_DrawList->AddRectFilled
		(
			a,
			ImVec2(b.x, a.y + headerH),
			headerColor,
			rounding,
			isCollapsed ? ImDrawFlags_RoundCornersAll : ImDrawFlags_RoundCornersTop
		);

		if (!isBypassed) // soft depth on the lower half of the header
		{
			painter.m_DrawList->AddRectFilledMultiColor
			(
				ImVec2(a.x, a.y + headerH * 0.45f),
				ImVec2(b.x, a.y + headerH - (isCollapsed ? rounding : 0.0f)),
				0,
				0,
				ui::WithAlpha(ui::PACKED_BLACK, 46),
				ui::WithAlpha(ui::PACKED_BLACK, 46)
			);

			painter.m_DrawList->AddLine
			(
				ImVec2(a.x + rounding, a.y + 0.5f),
				ImVec2(b.x - rounding, a.y + 0.5f),
				ui::WithAlpha(ui::PACKED_WHITE, 38),
				1.0f
			);
		}
		if (!isCollapsed)
		{
			painter.m_DrawList
				->AddLine(ImVec2(a.x, a.y + headerH), ImVec2(b.x, a.y + headerH), ui::WithAlpha(ui::PACKED_BLACK, 70), 1.0f);
		}

		painter.m_DrawList->AddRect(a, b, outline.m_Color, rounding, 0, outline.m_Width);
	}

	// The collapse chevron at the left of the header.
	void DrawCardChevron(const Painter& painter, const CardLayout& card)
	{
		const f32 cy = card.m_CenterY;
		const f32 chevronX = card.m_A.x + painter.ToScreenLength(14.0f);
		const f32 chevronSize = painter.ToScreenLength(4.0f);
		const u32 chevronColor = ui::WithAlpha(ui::ThemeColor(ui::ColorRole::SELECTION), 190);

		if (card.m_IsCollapsed)
		{
			painter.m_DrawList->AddTriangleFilled
			(
				ImVec2(chevronX - chevronSize * 0.6f, cy - chevronSize),
				ImVec2(chevronX - chevronSize * 0.6f, cy + chevronSize),
				ImVec2(chevronX + chevronSize * 0.9f, cy),
				chevronColor
			);
		}
		else
		{
			painter.m_DrawList->AddTriangleFilled
			(
				ImVec2(chevronX - chevronSize, cy - chevronSize * 0.6f),
				ImVec2(chevronX + chevronSize, cy - chevronSize * 0.6f),
				ImVec2(chevronX, cy + chevronSize * 0.9f),
				chevronColor
			);
		}
	}

	// The badge chip at the right of the header; returns the right edge left for the title.
	f32 DrawCardBadge(const Painter& painter, const CardLayout& card, const ui::NodeRow& node)
	{
		const ImVec2 b = card.m_B;
		const f32 cy = card.m_CenterY;
		f32 titleRight = b.x - painter.ToScreenLength(10.0f);

		if (node.m_Badge && node.m_Badge[0])
		{
			const f32 badgeWidth =
				painter.TextWidth(painter.m_Fonts->m_Bold, BADGE_FONT_SIZE, node.m_Badge) +
				painter.ToScreenLength(12.0f);

			const ImVec2 badgeTopLeft(b.x - painter.ToScreenLength(10.0f) - badgeWidth, cy - painter.ToScreenLength(8.0f));

			const ImVec2 badgeBottomRight(b.x - painter.ToScreenLength(10.0f), cy + painter.ToScreenLength(8.0f));

			painter.m_DrawList->AddRectFilled
			(
				badgeTopLeft,
				badgeBottomRight,
				ui::WithAlpha(ui::PACKED_BLACK, 90),
				painter.ToScreenLength(8.0f)
			);

			painter.DrawText
			(
				painter.m_Fonts->m_Bold,
				BADGE_FONT_SIZE,
				ImVec2
				(
					badgeTopLeft.x + painter.ToScreenLength(6.0f),
					cy - FontPixelSize(BADGE_FONT_SIZE, painter.m_Zoom) * 0.5f - 0.5f
				),
				ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT), 220),
				node.m_Badge
			);

			titleRight = badgeTopLeft.x - painter.ToScreenLength(6.0f);
		}

		return titleRight;
	}

	// The error mark or the compiling spinner left of the badge; returns the new right edge for the title.
	f32 DrawCardStatusIcon(const Painter& painter, const CardLayout& card, const ui::NodeRow& node, f32 titleRight)
	{
		const f32 cy = card.m_CenterY;

		if (node.m_Flags & ui::NODE_ERROR)
		{
			const ImVec2 c(titleRight - painter.ToScreenLength(8.0f), cy);
			painter.m_DrawList
				->AddCircleFilled(c, painter.ToScreenLength(8.0f), ui::ThemeColor(ui::ColorRole::STATUS_ERROR), 16);

			const f32 tw = painter.TextWidth(painter.m_Fonts->m_Bold, 12.0f, "!");
			painter.DrawText
			(
				painter.m_Fonts->m_Bold,
				12.0f,
				ImVec2(c.x - tw * 0.5f, c.y - FontPixelSize(12.0f, painter.m_Zoom) * 0.5f - 0.5f),
				ui::ThemeColor(ui::ColorRole::TITLE_BACKGROUND),
				"!"
			);

			titleRight = c.x - painter.ToScreenLength(12.0f);
		}
		else if (node.m_Flags & ui::NODE_COMPILING)
		{
			const ImVec2 c(titleRight - painter.ToScreenLength(8.0f), cy);
			const f32 arcStartAngle = painter.m_TimeSeconds * 6.0f;
			painter.m_DrawList->PathArcTo(c, painter.ToScreenLength(6.0f), arcStartAngle, arcStartAngle + PI * 1.4f, 14);

			painter.m_DrawList->PathStroke(ui::ThemeColor(ui::ColorRole::SELECTION), 0, 2.0f);
			titleRight = c.x - painter.ToScreenLength(12.0f);
		}

		return titleRight;
	}

	// The font a zoomed-out title is measured with (MeasureTitleBytes).
	struct TitleMeasure
	{
		const Painter* m_Painter = nullptr;
		f32 m_WorldSize = 0.0f;
	};

	f32 MeasureTitleBytes(const void* context, const char* text, size_t bytes)
	{
		const TitleMeasure& measure = *static_cast<const TitleMeasure*>(context);
		char buffer[MAX_SHORTENED_TEXT_BYTES + 1];
		// a cut at the buffer size must not end inside a multibyte character: the prefix is found on the source, where the
		// byte after the cut is still there
		const size_t count = ui::UTF8PrefixLength(text, std::min(bytes, MAX_SHORTENED_TEXT_BYTES));
		std::memcpy(buffer, text, count);
		buffer[count] = '\0';

		return measure.m_Painter->TextWidth(measure.m_Painter->m_Fonts->m_Bold, measure.m_WorldSize, buffer);
	}

	// A title too small to read at this zoom: drawn at CANVAS_ZOOMED_OUT_TITLE_PIXELS instead, word-wrapped over the whole card
	// (centred on it) and its last line shortened with an ellipsis. A card lower than one line shows no title; hovering a
	// shortened title shows it whole.
	void DrawZoomedOutTitle(const Painter& painter, const CardLayout& card, const ui::NodeRow& node)
	{
		const f32 pixels = painter.Px(ui::CANVAS_ZOOMED_OUT_TITLE_PIXELS);
		const f32 padding = painter.Px(ZOOMED_OUT_TITLE_PADDING);
		const ImVec4 clip(card.m_A.x + padding, card.m_A.y, card.m_B.x - padding, card.m_B.y);
		const f32 width = clip.z - clip.x;
		const f32 height = clip.w - clip.y;

		if (width <= 0.0f || height < pixels)
		{
			return;
		}

		const f32 lineHeight = pixels * ZOOMED_OUT_TITLE_LINE_SPACING;
		const u32 fittingLines = static_cast<u32>((height - pixels) / lineHeight) + 1u;
		const u32 maxLines = std::min(fittingLines, ZOOMED_OUT_TITLE_MAX_LINES);
		const TitleMeasure measure
		{
			.m_Painter = &painter,
			.m_WorldSize = pixels / painter.m_Zoom,
		};

		ui::TextLine lines[ZOOMED_OUT_TITLE_MAX_LINES];
		const u32 lineCount = ui::WrapTextLines(node.m_Title, width, maxLines, MeasureTitleBytes, &measure, lines);

		if (lineCount == 0)
		{
			return;
		}

		const u32 titleColor =
			card.m_IsBypassed ? ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT), 150)
			: ui::ThemeColor(ui::ColorRole::TEXT);

		const f32 blockHeight = pixels + lineHeight * static_cast<f32>(lineCount - 1);
		f32 y = (clip.y + clip.w - blockHeight) * 0.5f;
		char line[MAX_SHORTENED_TEXT_BYTES + 1];

		for (u32 i = 0; i < lineCount; ++i)
		{
			// a line over the buffer size is cut on a character boundary, found on the title itself
			const char* lineStart = node.m_Title + lines[i].m_Begin;
			const size_t lineBytes = std::min<size_t>(lines[i].m_End - lines[i].m_Begin, MAX_SHORTENED_TEXT_BYTES);
			const size_t bytes = ui::UTF8PrefixLength(lineStart, lineBytes);
			std::memcpy(line, lineStart, bytes);
			line[bytes] = '\0';
			// no hover tooltip here: it would keep a pointer to this buffer
			const ImVec2 position(clip.x, y);
			painter.DrawClippedText(painter.m_Fonts->m_Bold, measure.m_WorldSize, position, titleColor, line, clip, false);
			y += lineHeight;
		}

		const ui::TextLine& last = lines[lineCount - 1];
		const f32 lastLineWidth = MeasureTitleBytes(&measure, node.m_Title + last.m_Begin, last.m_End - last.m_Begin);
		const bool isShortened = lastLineWidth > width || node.m_Title[last.m_End] != '\0';

		if (card.m_IsHovered && isShortened)
		{
			painter.m_ClippedTextTooltip = node.m_Title;
		}
	}

	// The clipped title, struck through when the card is bypassed.
	void DrawCardTitle(const Painter& painter, const CardLayout& card, const ui::NodeRow& node, f32 titleRight)
	{
		if (FontPixelSize(TITLE_FONT_SIZE, painter.m_Zoom) < ui::CANVAS_LOD_MIN_READABLE_PIXELS)
		{
			DrawZoomedOutTitle(painter, card, node);

			return;
		}

		const ImVec2 a = card.m_A;
		const f32 cy = card.m_CenterY;
		const bool isBypassed = card.m_IsBypassed;
		const ImVec4 clip(a.x, a.y, titleRight, a.y + card.m_HeaderHeight);
		const f32 titleY = cy - FontPixelSize(TITLE_FONT_SIZE, painter.m_Zoom) * 0.5f - 0.5f;
		const u32 titleColor =
			isBypassed ? ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT), 150) : ui::ThemeColor(ui::ColorRole::TEXT);

		painter.DrawClippedText
		(
			painter.m_Fonts->m_Bold,
			TITLE_FONT_SIZE,
			ImVec2(a.x + painter.ToScreenLength(26.0f), titleY),
			titleColor,
			node.m_Title,
			clip,
			card.m_IsHovered
		);

		if (isBypassed)
		{
			const f32 tw = std::min
			(
				painter.TextWidth(painter.m_Fonts->m_Bold, TITLE_FONT_SIZE, node.m_Title),
				titleRight - a.x - painter.ToScreenLength(26.0f)
			);

			painter.StrikeThrough
			(
				ImVec2(a.x + painter.ToScreenLength(26.0f), cy),
				ImVec2(a.x + painter.ToScreenLength(26.0f) + tw, cy),
				titleColor
			);
		}
	}

	// While a link is dragged, whether this socket accepts it (glows) or not (dims).
	SocketLinkHighlight ClassifySocketForDraggedLink(const Painter& painter, u32 socketIndex)
	{
		SocketLinkHighlight highlight;

		if (painter.m_DraggedLinkType != ui::INVALID_INDEX && painter.m_State->m_LinkSourceSocket != socketIndex)
		{
			const bool isCompatible = ui::AcceptsDraggedLink(*painter.m_State, *painter.m_Graph, socketIndex);

			highlight.m_IsDimmed = !isCompatible;
			highlight.m_IsGlowing = isCompatible;
		}

		return highlight;
	}

	// The label of an input socket with its clipped text and value fields.
	void DrawInputSocketRow(
		const Painter& painter,
		const CardLayout& card,
		const ui::SocketRow& socket,
		u32 socketIndex,
		ImVec2 socketScreenPosition,
		f32 labelY,
		u32 labelColor,
		bool isDimmed
	)
	{
		const ui::CanvasState& canvasState = *painter.m_State;
		const ImVec2 a = card.m_A;
		const ImVec2 b = card.m_B;
		const f32 rowHeight = painter.ToScreenLength(ui::NODE_ROW_HEIGHT);
		const bool hasValueField = ui::HasValueField(canvasState, *painter.m_Graph, socketIndex);

		const ui::Rect field = hasValueField ? ui::ValueFieldRect(canvasState, socketIndex) : ui::Rect{};

		const ImVec2 fieldTopLeft = painter.ToScreen(field.min);
		const ImVec4 socketLabelClip
		(
			a.x,
			socketScreenPosition.y - rowHeight,
			hasValueField ? fieldTopLeft.x - painter.ToScreenLength(4.0f) : b.x,
			socketScreenPosition.y + rowHeight
		);

		painter.DrawClippedText
		(
			painter.m_Fonts->m_Regular,
			LABEL_FONT_SIZE,
			ImVec2(a.x + painter.ToScreenLength(16.0f), labelY),
			hasValueField && !isDimmed ? ui::ThemeColor(ui::ColorRole::TEXT_DIMMED) : labelColor,
			socket.m_Name,
			socketLabelClip,
			card.m_IsHovered
		);

		const u32 fieldCount = hasValueField ? ui::ComponentCountOf(socket) : 0u;

		for (u32 component = 0; component < fieldCount; ++component)
		{
			const bool isFieldHovered =
				canvasState.m_HoveredValueSocket == socketIndex &&
				canvasState.m_HoveredValueComponent == component;
			const bool isEdited =
				canvasState.m_ValueEdit.m_Socket == socketIndex &&
				canvasState.m_ValueEdit.m_Component == component;
			const bool isFieldEditable = ui::IsValueFieldEditable(socket.m_Type);
			const bool isHighlighted = isFieldEditable && (isFieldHovered || isEdited);

			const ui::Rect componentField = ui::ValueFieldRect(canvasState, socketIndex, component);
			DrawValueField
			(
				painter,
				painter.ToScreen(componentField.min),
				painter.ToScreen(componentField.max),
				socket,
				component,
				isHighlighted
			);
		}
	}

	// One socket row of a card: the link glow, the socket shape, then the label (and value fields of an input).
	void DrawCardSocketRow(
		const Painter& painter,
		const CardLayout& card,
		const ui::SocketRow& socket,
		u32 socketIndex,
		bool isOutput
	)
	{
		const ui::CanvasState& canvasState = *painter.m_State;
		CORE_ASSERT(socketIndex < canvasState.m_SocketPositions.size());
		const ImVec2 socketScreenPosition = painter.ToScreen(canvasState.m_SocketPositions[socketIndex]);

		const bool isSocketHovered = canvasState.m_HoveredSocket == socketIndex;
		const SocketLinkHighlight highlight = ClassifySocketForDraggedLink(painter, socketIndex);

		const bool isDimmed = highlight.m_IsDimmed;
		const bool isGpu = painter.IsGPU();

		if (highlight.m_IsGlowing && !isGpu)
		{
			painter.m_DrawList->AddCircle
			(
				socketScreenPosition,
				painter.ToScreenLength(ui::SOCKET_RADIUS + 4.0f),
				ui::WithAlpha(ui::ThemeColor(ui::ColorRole::ACCENT_HOVERED), 220),
				20,
				2.0f
			);
		}

		if (!isGpu)
		{
			DrawSocketShape
			(
				painter,
				socketScreenPosition,
				painter.ToScreenLength(ui::SOCKET_RADIUS),
				socket,
				isSocketHovered,
				isDimmed
			);
		}

		const f32 labelY = socketScreenPosition.y - FontPixelSize(LABEL_FONT_SIZE, painter.m_Zoom) * 0.5f - 0.5f;
		const u32 labelColor =
			isDimmed ? ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), 100)
			: ui::ThemeColor(ui::ColorRole::TEXT);

		if (isOutput)
		{
			const f32 tw = painter.TextWidth(painter.m_Fonts->m_Regular, LABEL_FONT_SIZE, socket.m_Name);

			const ImVec2 labelPosition(card.m_B.x - painter.ToScreenLength(16.0f) - tw, labelY);
			painter.DrawText(painter.m_Fonts->m_Regular, LABEL_FONT_SIZE, labelPosition, labelColor, socket.m_Name);

			// a long label reaches past the card's left edge
			painter.IncludeTextBounds
			(
				labelPosition,
				ImVec2(labelPosition.x + tw, labelPosition.y + FontPixelSize(LABEL_FONT_SIZE, painter.m_Zoom))
			);
		}
		else
		{
			DrawInputSocketRow(painter, card, socket, socketIndex, socketScreenPosition, labelY, labelColor, isDimmed);
		}
	}

	// Rows: outputs first, then inputs.
	void DrawCardSocketRows(const Painter& painter, const CardLayout& card, const ui::NodeRow& node)
	{
		const u32 socketCount = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
		const ui::GraphView& graph = *painter.m_Graph;
		const std::size_t graphSocketCount = graph.m_Sockets.size();

		for (u32 socketOffset = 0; socketOffset < socketCount; ++socketOffset)
		{
			const u32 socketIndex = node.m_FirstSocket + socketOffset;

			if (socketIndex >= graphSocketCount)
			{
				break; // a card that claims more sockets than the view has
			}

			const ui::SocketRow& socket = graph.m_Sockets[socketIndex];
			const bool isOutput = socketOffset < node.m_OutputCount;
			DrawCardSocketRow(painter, card, socket, socketIndex, isOutput);
		}
	}

	// The preview strip at the bottom of a card.
	void DrawCardPreview(const Painter& painter, const CardLayout& card, const ui::NodeRow& node, u32 nodeIndex)
	{
		const ImVec2 a = card.m_A;
		const ImVec2 b = card.m_B;
		// At the bottom of the card, under however many rows the sockets take (NodeCardHeight).
		const f32 previewTop = b.y - painter.ToScreenLength(ui::NODE_PREVIEW_HEIGHT + ui::NODE_PADDING * 0.5f);

		DrawPreview
		(
			painter,
			ImVec2(a.x + painter.ToScreenLength(ui::NODE_PADDING + 2.0f), previewTop),
			ImVec2
			(
				b.x - painter.ToScreenLength(ui::NODE_PADDING + 2.0f),
				previewTop + painter.ToScreenLength(ui::NODE_PREVIEW_HEIGHT)
			),
			node,
			nodeIndex
		);
	}

	// The card at low zoom: a coloured block under a title bar, plus the title (drawn larger when it would be too small to
	// read). No shadow, chevron, badge, sockets, labels, values or preview. A socket pin (2 * SOCKET_RADIUS) is under
	// CANVAS_LOD_MIN_READABLE_PIXELS wide on screen at every zoom that uses this, so the sockets go too.
	void DrawLowZoomCard(const Painter& painter, const CardLayout& card, const ui::NodeRow& node, const CardOutline& outline)
	{
		static_assert(ui::SOCKET_RADIUS * 2.0f * ui::CANVAS_LOD_LOW_ZOOM < ui::CANVAS_LOD_MIN_READABLE_PIXELS);
		const ImVec2 a = card.m_A;
		const ImVec2 b = card.m_B;
		const f32 headerBottom = card.m_IsCollapsed ? b.y : std::min(a.y + card.m_HeaderHeight, b.y);

		painter.m_DrawList->AddRectFilled
		(
			a,
			b,
			card.m_IsBypassed ? ui::ThemeColor(ui::ColorRole::NODE_BODY_DISABLED)
				: ui::ThemeColor(ui::ColorRole::NODE_BODY)
		);

		painter.m_DrawList->AddRectFilled
		(
			a,
			ImVec2(b.x, headerBottom),
			ui::WithAlpha(ui::ScaleBrightness(ui::NodeCategoryColor(node.m_Category), 0.9f), card.m_IsBypassed ? 110 : 255)
		);

		painter.m_DrawList->AddRect(a, b, outline.m_Color, 0.0f, 0, outline.m_Width);
		// a title too small to read is drawn larger, over the card (DrawZoomedOutTitle)
		DrawCardTitle(painter, card, node, b.x - painter.ToScreenLength(10.0f));
	}

	// While a link is dragged, the sockets it can drop on keep their glow and pin even at low zoom, so the valid targets stay
	// visible. Nothing is drawn when no link is dragged (m_DraggedLinkType is INVALID_INDEX).
	void DrawLowZoomDropTargets(const Painter& painter, const CardLayout& card, const ui::NodeRow& node)
	{
		if (painter.m_DraggedLinkType == ui::INVALID_INDEX || card.m_IsCollapsed)
		{
			return;
		}

		const ui::CanvasState& canvasState = *painter.m_State;
		const u32 socketCount = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
		const ui::GraphView& graph = *painter.m_Graph;
		const std::size_t graphSocketCount = graph.m_Sockets.size();

		for (u32 socketOffset = 0; socketOffset < socketCount; ++socketOffset)
		{
			const u32 socketIndex = node.m_FirstSocket + socketOffset;

			if (socketIndex >= graphSocketCount)
			{
				break;
			}

			const ui::SocketRow& socket = graph.m_Sockets[socketIndex];

			if (!ClassifySocketForDraggedLink(painter, socketIndex).m_IsGlowing)
			{
				continue;
			}

			const ImVec2 position = painter.ToScreen(canvasState.m_SocketPositions[socketIndex]);
			painter.m_DrawList->AddCircle
			(
				position,
				painter.ToScreenLength(ui::SOCKET_RADIUS + 4.0f),
				ui::WithAlpha(ui::ThemeColor(ui::ColorRole::ACCENT_HOVERED), 220),
				20,
				2.0f
			);

			DrawSocketShape
			(
				painter,
				position,
				painter.ToScreenLength(ui::SOCKET_RADIUS),
				socket,
				canvasState.m_HoveredSocket == socketIndex,
				false
			);
		}
	}

	// The low-zoom card: on the CPU its glow, blocks and drop targets, then the title; the GPU tables hold everything but the title.
	void DrawLowZoomCardContents(
		const Painter& painter,
		const CardLayout& card,
		const ui::NodeRow& node,
		const CardOutline& outline
	)
	{
		if (painter.IsGPU())
		{
			DrawCardTitle(painter, card, node, card.m_B.x - painter.ToScreenLength(10.0f));

			return;
		}

		if (card.m_IsSelected)
		{
			DrawCardGlow(painter, card);
		}

		DrawLowZoomCard(painter, card, node, outline);
		DrawLowZoomDropTargets(painter, card, node);
	}

	void DrawCard(const Painter& painter, u32 nodeIndex)
	{
		CORE_ASSERT(nodeIndex < painter.m_Graph->m_Nodes.size());
		CORE_ASSERT(nodeIndex < painter.m_State->m_NodeLayouts.size());
		const ui::NodeRow& node = painter.m_Graph->m_Nodes[nodeIndex];
		const CardLayout card = MakeCardLayout(painter, nodeIndex);
		const CardOutline outline = PickCardOutline(node, card);

		if (painter.m_IsLowZoomLod)
		{
			DrawLowZoomCardContents(painter, card, node, outline);

			return;
		}

		if (!painter.IsGPU())
		{
			DrawCardShadow(painter, card);

			if (card.m_IsSelected)
			{
				DrawCardGlow(painter, card);
			}

			DrawCardBody(painter, card, node, outline);
		}

		DrawCardChevron(painter, card);

		f32 titleRight = DrawCardBadge(painter, card, node);
		titleRight = DrawCardStatusIcon(painter, card, node, titleRight);
		DrawCardTitle(painter, card, node, titleRight);

		if (card.m_IsCollapsed)
		{
			return;
		}

		DrawCardSocketRows(painter, card, node);

		if (node.m_Flags & ui::NODE_SHOW_PREVIEW)
		{
			DrawCardPreview(painter, card, node, nodeIndex);
		}
	}

	void DrawReroute(const Painter& painter, u32 index)
	{
		if (painter.IsGPU())
		{
			return; // a disc with a ring: the GPU table holds all of it
		}

		const ui::CanvasState& canvasState = *painter.m_State;
		const ui::NodeRow& node = painter.m_Graph->m_Nodes[index];
		const ImVec2 c = painter.ToScreen(ui::RectCenter(canvasState.m_NodeLayouts[index].m_Rect));
		const std::size_t graphSocketCount = painter.m_Graph->m_Sockets.size();
		const bool hasOutput = node.m_OutputCount > 0 && node.m_FirstSocket < graphSocketCount;

		const ui::SocketType type = hasOutput ? painter.m_Graph->m_Sockets[node.m_FirstSocket].m_Type : ui::SocketType::FLOAT;
		const f32 radius = painter.ToScreenLength(ui::REROUTE_SIZE * 0.5f);
		const int segmentCount = painter.m_IsLowZoomLod ? static_cast<int>(ui::CANVAS_LOD_LINK_SEGMENTS) : 14;
		const bool selected = canvasState.m_IsNodeSelected[index];
		painter.m_DrawList->AddCircleFilled
		(
			c,
			radius + painter.ToScreenLength(2.0f),
			selected ? ui::ThemeColor(ui::ColorRole::SELECTION) : ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND),
			segmentCount
		);

		painter.m_DrawList->AddCircleFilled(c, radius, ui::SocketColor(type), segmentCount);

		if (canvasState.m_HoveredNode == index)
		{
			painter.m_DrawList->AddCircle
			(
				c,
				radius + painter.ToScreenLength(4.0f),
				ui::WithAlpha(ui::ThemeColor(ui::ColorRole::ACCENT_HOVERED), 200),
				16,
				1.5f
			);
		}
	}

	// Bezier segments of a link: 0 lets Dear ImGui pick, a few at low zoom.
	u32 LinkSegmentCount(const Painter& painter)
	{
		return painter.m_IsLowZoomLod ? ui::CANVAS_LOD_LINK_SEGMENTS : 0;
	}

	// The coloured line of a link: one colour, or two halves where the socket types differ (one colour at low zoom).
	void StrokeLinkBody(const Painter& painter, const ui::Bezier& curve, u32 fromColor, u32 toColor, f32 width)
	{
		if (fromColor == toColor || painter.m_IsLowZoomLod)
		{
			StrokeBezier(painter, curve, fromColor, width, LinkSegmentCount(painter));

			return;
		}

		ui::Bezier left;
		ui::Bezier right;
		SplitBezier(curve, left, right);
		StrokeBezier(painter, left, fromColor, width);
		StrokeBezier(painter, right, toColor, width);
	}

	// The curve of a link from the screen position `from` of an output to `to` of an input. The handles scale with the zoom,
	// so the curve is built in screen space from screen endpoints, with MakeLinkCurve's shape and zoom-scaled handles.
	ui::Bezier MakeScreenLinkCurve(const Painter& painter, core::Vec2 from, core::Vec2 to)
	{
		const f32 handleLength = std::clamp
		(
			std::fabs(to.x - from.x) * 0.5f,
			ui::MIN_LINK_HANDLE_LENGTH * painter.m_Zoom,
			ui::MAX_LINK_HANDLE_LENGTH * painter.m_Zoom
		);

		return ui::Bezier
		{
			.p0 = from,
			.p1 = { .x = from.x + handleLength, .y = from.y },
			.p2 = { .x = to.x - handleLength, .y = to.y },
			.p3 = to,
		};
	}

	ui::Bezier BuildScreenLinkCurve(const Painter& painter, const ui::CanvasState& canvasState, const ui::LinkRow& link)
	{
		const core::Vec2 from =
			ui::WorldToScreen(canvasState.m_View, painter.m_Origin, canvasState.m_SocketPositions[link.m_FromSocket]);

		const core::Vec2 to =
			ui::WorldToScreen(canvasState.m_View, painter.m_Origin, canvasState.m_SocketPositions[link.m_ToSocket]);

		return MakeScreenLinkCurve(painter, from, to);
	}

	// Strokes one visible link: the outline or shadow first, then the body.
	void StrokeLink(
		const Painter& painter,
		const ui::CanvasState& canvasState,
		const ui::Bezier& curve,
		u32 linkIndex,
		u32 selectedLink
	)
	{
		const ui::GraphView& graphView = *painter.m_Graph;
		const ui::LinkRow& link = graphView.m_Links[linkIndex];
		const ui::SocketType fromType = graphView.m_Sockets[link.m_FromSocket].m_Type;
		const ui::SocketType toType = graphView.m_Sockets[link.m_ToSocket].m_Type;
		// The selected link and the one a moved node is about to go into are outlined.
		const bool isOutlined = selectedLink == linkIndex || canvasState.m_InsertTarget.m_Link == linkIndex;
		const bool hot = isOutlined || canvasState.m_HoveredLink == linkIndex;
		const u32 fromNode = canvasState.m_SocketOwnerNodes[link.m_FromSocket];
		const u32 toNode = canvasState.m_SocketOwnerNodes[link.m_ToSocket];
		const bool isHighlighted = canvasState.m_IsNodeSelected[fromNode] || canvasState.m_IsNodeSelected[toNode];
		const u32 alpha = hot || isHighlighted ? 255 : LINK_ALPHA;
		const f32 linkWidthScale = ui::LinkWidthScale(hot, isHighlighted);
		const f32 baseWidth =
			painter.m_IsLowZoomLod
			? painter.Px(ui::CANVAS_LOD_LINK_WIDTH)
			: std::max(LINK_WIDTH * painter.m_Zoom, 1.0f);

		const f32 width = baseWidth * linkWidthScale;
		const u32 segmentCount = LinkSegmentCount(painter);
		const u32 fromColor = ui::WithAlpha
		(
			hot ? ui::MixColors(ui::SocketColor(fromType), ui::PACKED_WHITE, 0.35f) : ui::SocketColor(fromType),
			alpha
		);

		if (isOutlined)
		{
			StrokeBezier
			(
				painter,
				curve,
				ui::ThemeColor(ui::ColorRole::SELECTION),
				width + painter.Px(SELECTED_LINK_OUTLINE_WIDTH),
				segmentCount
			);
		}
		else if ((isHighlighted || hot) && !painter.m_IsLowZoomLod)
		{
			StrokeBezier(painter, curve, ui::WithAlpha(ui::PACKED_BLACK, 80), width + 3.0f);
		}

		const u32 toColor = ui::WithAlpha(ui::SocketColor(toType), alpha);
		StrokeLinkBody(painter, curve, fromColor, fromType != toType ? toColor : fromColor, width);
	}

	void DrawLinks(const Painter& painter, ui::CanvasState& canvasState)
	{
		PROFILE_ZONE("ui.links");
		const ui::GraphView& graphView = *painter.m_Graph;
		const ui::Rect screenRect = ui::ExpandRect
		(
			{ .min = FromImVec2(ToImVec2(painter.m_Origin)),
			.max = painter.m_Origin + canvasState.m_ScreenSize },
			40.0f
		);

		u32 visibleLinkCount = 0;
		const u32 selectedLink = ui::SelectedLink(canvasState, graphView);

		for (u32 linkIndex = 0; linkIndex < graphView.m_Links.size(); ++linkIndex)
		{
			const ui::LinkRow& link = graphView.m_Links[linkIndex];

			if (!ui::HasOwnedEnds(canvasState, link))
			{
				continue;
			}

			const ui::Bezier curve = BuildScreenLinkCurve(painter, canvasState, link);

			if (!ui::DoRectsOverlap(ui::BezierBounds(curve), screenRect))
			{
				continue;
			}

			++visibleLinkCount;

			if (!painter.IsGPU())
			{
				StrokeLink(painter, canvasState, curve, linkIndex, selectedLink);
			}
		}

		const bool isGpu = painter.IsGPU();
		const bool hasLinks = !graphView.m_Links.empty();

		if (isGpu && hasLinks)
		{
			painter.AddGPUCommand(ui::CanvasGPUCommand{
				.m_Type = ui::CanvasGPUCommandType::WIRES,
				.m_Count = static_cast<u32>(graphView.m_Links.size()),
			});
		}

		canvasState.m_Stats.m_VisibleLinkCount = visibleLinkCount;
	}

	// The world rectangle that holds the drawn curve of `link` and `margin` around it. A Bezier curve lies inside the hull of its
	// control points, and the handles are the ones the drawing uses (their length does not depend on the zoom in world units).
	ui::Rect LinkHoverBounds(const ui::CanvasState& canvasState, const ui::LinkRow& link, f32 margin)
	{
		const core::Vec2 from = canvasState.m_SocketPositions[link.m_FromSocket];
		const core::Vec2 to = canvasState.m_SocketPositions[link.m_ToSocket];
		const f32 handle = std::clamp(std::fabs(to.x - from.x) * 0.5f, ui::MIN_LINK_HANDLE_LENGTH, ui::MAX_LINK_HANDLE_LENGTH);

		const f32 left = std::min({ from.x, from.x + handle, to.x - handle, to.x });
		const f32 right = std::max({ from.x, from.x + handle, to.x - handle, to.x });

		return ui::ExpandRect
		(
			{
				.min = { .x = left, .y = std::min(from.y, to.y) },
				.max = { .x = right, .y = std::max(from.y, to.y) },
			},
			margin
		);
	}

	// Files the links that have both ends on cards in the link layer of the hit grid, once per BuildHitGrid. A graph the layer
	// cannot hold keeps the brute-force test.
	void BuildLinkHitLayer(ui::CanvasState& canvasState, const ui::GraphView& graphView)
	{
		ui::HitGrid& grid = canvasState.m_HitGrid;

		if (grid.m_WasLinkLayerTried)
		{
			return;
		}

		grid.m_WasLinkLayerTried = true;
		const u32 linkCount = static_cast<u32>(graphView.m_Links.size());

		if (!grid.m_Cards.m_IsReady || linkCount > ui::HIT_ID_INDEX_MASK)
		{
			return; // no grid was built for this frame
		}

		ui::HitLayerBuilder builder(grid, grid.m_Links);

		for (u32 l = 0; l < linkCount; ++l)
		{
			if (ui::HasOwnedEnds(canvasState, graphView.m_Links[l]))
			{
				builder.Count(LinkHoverBounds(canvasState, graphView.m_Links[l], grid.m_LinkMargin));
			}
		}

		if (!builder.Seal())
		{
			return;
		}

		for (u32 l = linkCount; l-- > 0;)
		{
			if (ui::HasOwnedEnds(canvasState, graphView.m_Links[l]))
			{
				builder.Place(l, LinkHoverBounds(canvasState, graphView.m_Links[l], grid.m_LinkMargin));
			}
		}

		builder.Finish();
	}

	// Distance from the cursor to link `l` when it is nearer than `bestDistance`: updates the best link. Links are offered in
	// ascending index, so an equal distance keeps the earlier link.
	void TestLinkHover(const Painter& painter, const ui::CanvasState& canvasState, u32 l, u32& bestLink, f32& bestDistance)
	{
		const ui::LinkRow& link = painter.m_Graph->m_Links[l];

		if (!ui::HasOwnedEnds(canvasState, link))
		{
			return;
		}

		const core::Vec2 mousePosition = FromImVec2(painter.m_MousePosition);
		const ui::Bezier curve = BuildScreenLinkCurve(painter, canvasState, link);

		if (!ui::ContainsPoint(ui::ExpandRect(ui::BezierBounds(curve), bestDistance), mousePosition))
		{
			return;
		}

		// At low zoom the link is drawn as a few straight segments, so it is hit-tested as the same polyline.
		const u32 hitSegments = painter.m_IsLowZoomLod ? LinkSegmentCount(painter) : LINK_HOVER_SEGMENTS;
		const f32 distance = ui::DistanceToBezier(curve, mousePosition, hitSegments);

		if (distance < bestDistance)
		{
			bestDistance = distance;
			bestLink = l;
		}
	}

	u32 FindHoveredLink(const Painter& painter, ui::CanvasState& canvasState, core::Vec2 mouseWorld)
	{
		const ui::GraphView& graphView = *painter.m_Graph;
		u32 bestLink = ui::INVALID_INDEX;
		f32 bestDistance = painter.Px(LINK_HOVER_DISTANCE);
		BuildLinkHitLayer(canvasState, graphView);
		ui::HitCell cell;

		if (!ui::FindHitCell(canvasState.m_HitGrid, canvasState.m_HitGrid.m_Links, mouseWorld, cell))
		{
			for (u32 l = 0; l < graphView.m_Links.size(); ++l)
			{
				TestLinkHover(painter, canvasState, l, bestLink, bestDistance);
			}

			return bestLink;
		}

		// the cell holds every link whose curve can come within the hover distance of the cursor
		for (const u32* id = cell.m_Begin; id != cell.m_End; ++id)
		{
			TestLinkHover(painter, canvasState, *id, bestLink, bestDistance);
		}

		return bestLink;
	}

	struct OverlayRects
	{
		ui::Rect m_Minimap;
		ui::Rect m_ZoomInButton;
		ui::Rect m_ZoomOutButton;
		ui::Rect m_FitButton;
	};

	OverlayRects ComputeOverlayRects(const ui::CanvasState& canvasState, const ui::CanvasOptions& options)
	{
		OverlayRects rects{};
		const core::Vec2 bottomRight = canvasState.m_ScreenOrigin + canvasState.m_ScreenSize;
		const ui::View& view = canvasState.m_View;
		const f32 margin = ScaledPixels(view, OVERLAY_MARGIN);
		const f32 minimapWidth = ScaledPixels(view, MINIMAP_WIDTH);
		const f32 minimapHeight = ScaledPixels(view, MINIMAP_HEIGHT);
		const f32 buttonSize = ScaledPixels(view, ZOOM_BUTTON_SIZE);
		const f32 buttonGap = ScaledPixels(view, ZOOM_BUTTON_GAP);

		if (options.m_ShowMinimap)
		{
			rects.m_Minimap = ui::MakeRect
			(
				{ .x = bottomRight.x - margin - minimapWidth,
				.y = bottomRight.y - margin - minimapHeight },
				{ .x = minimapWidth, .y = minimapHeight }
			);
		}
		else
		{
			rects.m_Minimap =
				ui::MakeRect({ .x = bottomRight.x - margin, .y = bottomRight.y - margin }, { .x = 0.0f, .y = 0.0f });
		}

		if (options.m_ShowOverlays)
		{
			const f32 x = rects.m_Minimap.min.x - buttonGap * 2.0f - buttonSize;
			const f32 bottom = bottomRight.y - margin;
			rects.m_FitButton = ui::MakeRect({ .x = x, .y = bottom - buttonSize }, { .x = buttonSize, .y = buttonSize });

			rects.m_ZoomOutButton =
				ui::MakeRect({ .x = x, .y = bottom - buttonSize * 2.0f - buttonGap }, { .x = buttonSize, .y = buttonSize });

			rects.m_ZoomInButton = ui::MakeRect
			(
				{ .x = x, .y = bottom - buttonSize * 3.0f - buttonGap * 2.0f },
				{ .x = buttonSize, .y = buttonSize }
			);
		}

		return rects;
	}

	// Minimap mapping: world bounds (padded) to the minimap rectangle, aspect preserved.
	struct MinimapTransform
	{
		core::Vec2 m_Origin; // screen position of world bounds min
		f32 m_Scale = 1.0f;
		ui::Rect m_World;
	};

	// The world rectangle the minimap shows when no minimap drag holds it still.
	ui::Rect MinimapShownWorld(const ui::CanvasState& canvasState, const ui::Rect& viewWorld)
	{
		return ui::ExpandRect(ui::RectUnion(canvasState.m_Bounds, viewWorld), MINIMAP_WORLD_PADDING);
	}

	MinimapTransform MakeMinimapTransform(
		const ui::CanvasState& canvasState,
		const ui::Rect& minimapRect,
		const ui::Rect& viewWorld
	)
	{
		MinimapTransform map;
		map.m_World = canvasState.m_DragType == ui::DragType::MINIMAP
			? canvasState.m_MinimapWorld
																	  : MinimapShownWorld(canvasState, viewWorld);

		const core::Vec2 worldSize = ui::RectSize(map.m_World);
		const core::Vec2 minimapSize = ui::RectSize(minimapRect);
		map.m_Scale = std::min
		(
			(minimapSize.x - 12.0f) / std::max(worldSize.x, 1.0f),
			(minimapSize.y - 12.0f) / std::max(worldSize.y, 1.0f)
		);

		map.m_Origin =
		{
			.x = minimapRect.min.x + (minimapSize.x - worldSize.x * map.m_Scale) * 0.5f,
			.y = minimapRect.min.y + (minimapSize.y - worldSize.y * map.m_Scale) * 0.5f,
		};

		return map;
	}

	core::Vec2 MinimapToWorld(const MinimapTransform& map, core::Vec2 screen)
	{
		return map.m_World.min + (screen - map.m_Origin) * (1.0f / map.m_Scale);
	}

	core::Vec2 WorldToMinimap(const MinimapTransform& map, core::Vec2 world)
	{
		return map.m_Origin + (world - map.m_World.min) * map.m_Scale;
	}

	enum class OverlayButtonType : u8
	{
		ZOOM_IN,
		ZOOM_OUT,
		FIT,
	};

	// The four corner brackets of the fit button, around the centre `c`.
	void DrawFitBrackets(const Painter& painter, ImVec2 c, u32 iconColor, f32 iconThickness)
	{
		const f32 bracketHalfSize = painter.Px(FIT_BRACKET_HALF_SIZE);
		const f32 bracketLength = painter.Px(FIT_BRACKET_LENGTH);
		const f32 signs[2] = { -1.0f, 1.0f };

		for (f32 signX : signs)
		{
			for (f32 signY : signs)
			{
				const ImVec2 corner(c.x + signX * bracketHalfSize, c.y + signY * bracketHalfSize);

				painter.m_DrawList
					->AddLine(corner, ImVec2(corner.x - signX * bracketLength, corner.y), iconColor, iconThickness);

				painter.m_DrawList
					->AddLine(corner, ImVec2(corner.x, corner.y - signY * bracketLength), iconColor, iconThickness);
			}
		}
	}

	void DrawOverlayButton(const Painter& painter, const ui::Rect& rect, OverlayButtonType buttonType, bool isHovered)
	{
		const ImVec2 a = ToImVec2(rect.min);
		const ImVec2 b = ToImVec2(rect.max);
		painter.m_DrawList->AddRectFilled
		(
			a,
			b,
			isHovered ? ui::ThemeColor(ui::ColorRole::BUTTON_HOVERED)
				: ui::ThemeColor(ui::ColorRole::OVERLAY_BACKGROUND),
			painter.Px(OVERLAY_BUTTON_ROUNDING)
		);

		painter.m_DrawList->AddRect(a, b, ui::ThemeColor(ui::ColorRole::BORDER), painter.Px(OVERLAY_BUTTON_ROUNDING));

		const ImVec2 c((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
		const u32 iconColor = ui::ThemeColor(ui::ColorRole::TEXT);
		const f32 iconHalfSize = painter.Px(OVERLAY_ICON_HALF_SIZE);
		const f32 iconThickness = painter.Px(OVERLAY_ICON_THICKNESS);

		if (buttonType == OverlayButtonType::ZOOM_IN ||
			buttonType == OverlayButtonType::ZOOM_OUT) // plus, minus
		{
			painter.m_DrawList
				->AddLine(ImVec2(c.x - iconHalfSize, c.y), ImVec2(c.x + iconHalfSize, c.y), iconColor, iconThickness);

			if (buttonType == OverlayButtonType::ZOOM_IN)
			{
				painter.m_DrawList
					->AddLine(ImVec2(c.x, c.y - iconHalfSize), ImVec2(c.x, c.y + iconHalfSize), iconColor, iconThickness);
			}
		}
		else // fit: four corner brackets
		{
			DrawFitBrackets(painter, c, iconColor, iconThickness);
		}
	}

	void DrawMinimap(
		const Painter& painter,
		const ui::CanvasState& canvasState,
		const OverlayRects& overlays,
		core::Vec2 canvasSize
	)
	{
		PROFILE_ZONE("ui.minimap");
		const ui::GraphView& graphView = *painter.m_Graph;
		const ImVec2 a = ToImVec2(overlays.m_Minimap.min);
		const ImVec2 b = ToImVec2(overlays.m_Minimap.max);
		painter.m_DrawList
			->AddRectFilled(a, b, ui::ThemeColor(ui::ColorRole::OVERLAY_BACKGROUND), painter.Px(MINIMAP_ROUNDING));

		const ui::Rect viewWorld = ui::VisibleWorldRect(canvasState.m_View, canvasSize);
		const MinimapTransform map = MakeMinimapTransform(canvasState, overlays.m_Minimap, viewWorld);

		painter.m_DrawList->PushClipRect(a, b, true);

		for (u32 frameIndex = 0; frameIndex < graphView.m_Frames.size(); ++frameIndex)
		{
			const ui::FrameRow& frame = graphView.m_Frames[frameIndex];
			const ui::Rect worldRect = ShownFrameRect(canvasState, frame, frameIndex);
			const core::Vec2 frameMin = WorldToMinimap(map, worldRect.min);
			const core::Vec2 frameMax = WorldToMinimap(map, worldRect.max);
			painter.m_DrawList->AddRectFilled
			(
				ToImVec2(frameMin),
				ToImVec2(frameMax),
				ui::WithAlpha(ui::FrameColor(frame.m_NestingDepth), 45),
				2.0f
			);
		}

		const u32 nodeStride = graphView.m_Nodes.size() > MINIMAP_NODE_BUDGET
			? static_cast<u32>(graphView.m_Nodes.size() / MINIMAP_NODE_BUDGET) + 1
			: 1;

		for (u32 i = 0; i < graphView.m_Nodes.size(); i += nodeStride)
		{
			const ui::Rect& nodeRect = canvasState.m_NodeLayouts[i].m_Rect;
			const core::Vec2 nodeMin = WorldToMinimap(map, nodeRect.min);
			const core::Vec2 nodeMax = WorldToMinimap(map, nodeRect.max);
			painter.m_DrawList->AddRectFilled
			(
				ToImVec2(nodeMin),
				ImVec2(std::max(nodeMax.x, nodeMin.x + 2.0f), std::max(nodeMax.y, nodeMin.y + 2.0f)),
				ui::NodeCategoryColor(graphView.m_Nodes[i].m_Category),
				1.0f
			);
		}

		const core::Vec2 viewMin = WorldToMinimap(map, viewWorld.min);
		const core::Vec2 viewMax = WorldToMinimap(map, viewWorld.max);
		painter.m_DrawList->AddRectFilled
		(
			ToImVec2(viewMin),
			ToImVec2(viewMax),
			ui::WithAlpha(ui::ThemeColor(ui::ColorRole::ACCENT), 26),
			2.0f
		);

		painter.m_DrawList->AddRect(ToImVec2(viewMin), ToImVec2(viewMax), ui::ThemeColor(ui::ColorRole::ACCENT), 2.0f, 0, 1.5f);

		painter.m_DrawList->PopClipRect();
		painter.m_DrawList->AddRect(a, b, ui::ThemeColor(ui::ColorRole::BORDER), painter.Px(MINIMAP_ROUNDING));
	}

	// The status pill ends before maxRightX (the zoom buttons): the hint goes first, then the text is clipped.
	void DrawStatusPill(const Painter& painter, const ui::CanvasState& canvasState, f32 maxRightX)
	{
		const int zoomPercent = static_cast<int>(std::lround(canvasState.m_View.m_Zoom * 100.0f));
		const f32 fontPixelSize = painter.Px(STATUS_FONT_SIZE);
		const f32 paddingX = painter.Px(STATUS_PADDING_X);
		const f32 paddingY = painter.Px(STATUS_PADDING_Y);
		const f32 rounding = painter.Px(STATUS_ROUNDING);
		const f32 margin = painter.Px(OVERLAY_MARGIN);
		const f32 left = canvasState.m_ScreenOrigin.x + margin;
		const f32 availableTextWidth = maxRightX - margin - left - paddingX * 2.0f;

		if (availableTextWidth <= 0.0f)
		{
			return;
		}

		char counts[64];
		ui::FormatGraphCounts(counts, sizeof(counts), canvasState.m_Stats);
		char text[128];
		std::snprintf(text, sizeof(text), "%d%%   %s   |   right-drag pans", zoomPercent, counts);

		ImFont* const regularFont = painter.m_Fonts->m_Regular;
		ImVec2 textSize = regularFont->CalcTextSizeA(fontPixelSize, FLT_MAX, 0.0f, text);

		if (textSize.x > availableTextWidth)
		{
			std::snprintf(text, sizeof(text), "%d%%   %s", zoomPercent, counts);

			textSize = regularFont->CalcTextSizeA(fontPixelSize, FLT_MAX, 0.0f, text);
		}

		const f32 textWidth = std::min(textSize.x, availableTextWidth);
		const ImVec2 a(left, canvasState.m_ScreenOrigin.y + canvasState.m_ScreenSize.y - margin - textSize.y - paddingY * 2.0f);
		const ImVec2 b(a.x + textWidth + paddingX * 2.0f, a.y + textSize.y + paddingY * 2.0f);
		painter.m_DrawList->AddRectFilled(a, b, ui::ThemeColor(ui::ColorRole::OVERLAY_BACKGROUND), rounding);

		painter.m_DrawList->AddRect(a, b, ui::ThemeColor(ui::ColorRole::BORDER), rounding);

		// Clipped on the CPU: a pushed clip rect would add draw calls, also when the text fits.
		const ImVec4 textClip(a.x + paddingX, a.y, b.x - paddingX, b.y);
		painter.m_DrawList->AddText
		(
			painter.m_Fonts->m_Regular,
			fontPixelSize,
			ImVec2(a.x + paddingX, a.y + paddingY),
			ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
			text,
			nullptr,
			0.0f,
			&textClip
		);
	}

	void SelectSingleNode(ui::CanvasState& canvasState, u32 node)
	{
		ui::ClearSelection(canvasState);

		if (node != ui::INVALID_INDEX)
		{
			canvasState.m_IsNodeSelected.Set(node);
		}
	}

	// Select the frame and every node whose rectangle lies inside it, so dragging the frame moves its children.
	void SelectFrameWithChildren(ui::CanvasState& canvasState, const ui::GraphView& graphView, u32 frame)
	{
		const ui::FrameRow& fr = graphView.m_Frames[frame];
		const ui::Rect frameRect = ui::MakeRect(fr.m_Position, fr.m_Size);
		canvasState.m_IsFrameSelected.Set(frame);

		for (u32 i = 0; i < graphView.m_Nodes.size(); ++i)
		{
			if (ui::DoesFrameHold(frameRect, canvasState.m_NodeLayouts[i].m_Rect))
			{
				canvasState.m_IsNodeSelected.Set(i);
			}
		}

		for (u32 f = 0; f < graphView.m_Frames.size(); ++f)
		{
			if (f == frame)
			{
				continue;
			}

			const ui::FrameRow& other = graphView.m_Frames[f];
			const bool isInsideFrame = ui::DoesFrameHold(frameRect, ui::MakeRect(other.m_Position, other.m_Size));

			if (isInsideFrame)
			{
				canvasState.m_IsFrameSelected.Set(f);
			}
		}
	}

	// Decides the (output, input) order of a finished link drag and reports it.
	void FinishLink(ui::CanvasState& canvasState, const ui::GraphView& graphView, u32 targetSocket, ui::CanvasEvents& events)
	{
		const u32 sourceSocket = canvasState.m_LinkSourceSocket;

		if (targetSocket == ui::INVALID_INDEX)
		{
			// Released on empty canvas (not over another node). A picked-up link is only removed; a new one offers to
			// create a node there.
			if (canvasState.m_DetachedLink != ui::INVALID_INDEX)
			{
				events.m_RemovedLinks.push_back(canvasState.m_DetachedLink);
			}
			else
			{
				events.m_WasLinkDroppedOnEmpty = true;
				events.m_DroppedLinkSocket = sourceSocket;
			}

			return;
		}

		if (canvasState.m_DetachedLink != ui::INVALID_INDEX &&
			targetSocket == graphView.m_Links[canvasState.m_DetachedLink].m_ToSocket)
		{
			return; // a picked-up link put back on its own input: nothing changed
		}

		const ui::NodeRow& fromNode = graphView.m_Nodes[canvasState.m_SocketOwnerNodes[sourceSocket]];
		const bool fromIsOutput = (sourceSocket - fromNode.m_FirstSocket) < fromNode.m_OutputCount;
		const ui::NodeRow& toNode = graphView.m_Nodes[canvasState.m_SocketOwnerNodes[targetSocket]];
		const bool toIsOutput = (targetSocket - toNode.m_FirstSocket) < toNode.m_OutputCount;

		if (fromIsOutput == toIsOutput ||
			canvasState.m_SocketOwnerNodes[sourceSocket] == canvasState.m_SocketOwnerNodes[targetSocket])
		{
			return; // same side or same node: the drag is cancelled and a picked-up link stays
		}

		const u32 outputSocket = fromIsOutput ? sourceSocket : targetSocket;
		const u32 inputSocket = fromIsOutput ? targetSocket : sourceSocket;

		if (ui::CanConnectSockets(graphView, outputSocket, inputSocket))
		{
			if (canvasState.m_DetachedLink != ui::INVALID_INDEX)
			{
				events.m_MovedLinks.push_back(
				{
					.m_Link = canvasState.m_DetachedLink,
					.m_FromSocket = outputSocket,
					.m_ToSocket = inputSocket,
				});
			}
			else
			{
				events.m_AddedLinks.push_back({ .m_FromSocket = outputSocket,
					.m_ToSocket = inputSocket });
			}
		}
	}

	// How far the pointer moves before a press is a drag, in screen pixels.
	f32 DragThreshold(const ui::CanvasState& canvasState)
	{
		const bool isFinger = ImGui::GetIO().MouseSource == ImGuiMouseSource_TouchScreen;
		const f32 pixels = isFinger ? ui::TOUCH_DRAG_THRESHOLD_PIXELS : CLICK_THRESHOLD_PIXELS;

		return ScaledPixels(canvasState.m_View, pixels);
	}

	bool IsPastClickThreshold(const ui::CanvasState& canvasState, core::Vec2 screenDelta)
	{
		const f32 threshold = DragThreshold(canvasState);

		const f32 distanceX = std::fabs(screenDelta.x);
		const f32 distanceY = std::fabs(screenDelta.y);

		return distanceX > threshold || distanceY > threshold;
	}

	// The socket the dragged link takes on the hovered card's body. A picked-up link over the card it was picked from
	// takes none, so that letting go there does not move it to another input.
	u32 HoveredBodyDropSocket(const ui::CanvasState& canvasState, const ui::GraphView& graphView)
	{
		const u32 node = canvasState.m_HoveredNode;

		if (canvasState.m_DetachedLink < graphView.m_Links.size())
		{
			const u32 pickedFrom = graphView.m_Links[canvasState.m_DetachedLink].m_ToSocket;

			const std::size_t ownerCount = canvasState.m_SocketOwnerNodes.size();

			if (pickedFrom < ownerCount && canvasState.m_SocketOwnerNodes[pickedFrom] == node)
			{
				return ui::INVALID_INDEX;
			}
		}

		return ui::BodyDropSocket(canvasState, graphView, node, canvasState.m_LinkSourceSocket);
	}

	// The link the running move would put its node into: only a node that is moved by itself goes into one.
	// `layoutShift` is what the move added to its offset since the cached layout was computed.
	ui::LinkInsert FindMoveInsert(
		const ui::CanvasState& canvasState,
		const ui::GraphView& graphView,
		core::Vec2 layoutShift,
		core::Vec2 mouseWorld
	)
	{
		const u32 node = canvasState.m_PressedNode;

		const u32 selectionSize = canvasState.m_IsNodeSelected.Size();

		if (node >= selectionSize || !canvasState.m_IsNodeSelected[node])
		{
			return {};
		}

		const u32 selectedNodeCount = ui::SelectedNodeCount(canvasState);

		if (selectedNodeCount != 1)
		{
			return {};
		}

		const bool isAnyFrameSelected = canvasState.m_IsFrameSelected.Any();

		if (isAnyFrameSelected)
		{
			return {};
		}

		ui::Rect nodeRect = canvasState.m_NodeLayouts[node].m_Rect;
		nodeRect.min = nodeRect.min + layoutShift;
		nodeRect.max = nodeRect.max + layoutShift;

		return ui::FindLinkInsert(canvasState, graphView, node, nodeRect, mouseWorld);
	}

	// The keys that turn a click on a link or a socket into removing it: Alt alone.
	bool IsBreakClickHeld(const ImGuiIO& io)
	{
		return io.KeyAlt && !io.KeyCtrl && !io.KeyShift;
	}

	void ReportSocketLinkRemoval(const ui::GraphView& graphView, u32 socket, ui::CanvasEvents& events)
	{
		for (u32 link = 0; link < graphView.m_Links.size(); ++link)
		{
			if (graphView.m_Links[link].m_FromSocket == socket ||
				graphView.m_Links[link].m_ToSocket == socket)
			{
				events.m_RemovedLinks.push_back(link);
			}
		}
	}

	void PanByScreenDelta(ui::CanvasState& canvasState, core::Vec2 screenDelta)
	{
		canvasState.m_View.m_Pan = canvasState.m_View.m_Pan - screenDelta * (1.0f / ui::PixelsPerWorldUnit(canvasState.m_View));
	}

	// How deep a cursor at `position` is in the edge zones of a canvas side from `low` to `high`: from -1 (at or beyond
	// `low`) through 0 (in neither zone) to 1 (at or beyond `high`).
	f32 EdgeZoneDepth(f32 position, f32 low, f32 high, f32 zone)
	{
		const f32 depthAtLow = std::clamp((low + zone - position) / zone, 0.0f, 1.0f);
		const f32 depthAtHigh = std::clamp((position - high + zone) / zone, 0.0f, 1.0f);

		return depthAtHigh - depthAtLow;
	}

	// The depth one axis pans with: beyond an edge it counts at once, inside an edge zone only after the cursor has stayed
	// there for EDGE_PAN_DELAY_SECONDS. `zoneSeconds` is that stay, which this frame adds to or ends.
	f32 EdgePanDepth(f32 position, f32 low, f32 high, f32 zone, f32 frameSeconds, f32& zoneSeconds)
	{
		const f32 depth = EdgeZoneDepth(position, low, high, zone);
		const bool isBeyond = position < low || position >= high;

		if (depth == 0.0f || isBeyond)
		{
			zoneSeconds = 0.0f;

			return depth;
		}

		zoneSeconds += frameSeconds;

		return zoneSeconds >= ui::EDGE_PAN_DELAY_SECONDS ? depth : 0.0f;
	}

	// A move, box select or link drag held at an edge of the canvas brings what lies beyond that edge into view.
	void PanAtCanvasEdge(ui::CanvasState& canvasState, const ImGuiIO& io, core::Vec2 mouseScreen)
	{
		const ui::DragType type = canvasState.m_DragType;
		const bool isGraphDrag = type == ui::DragType::MOVE || type == ui::DragType::BOX_SELECT || type == ui::DragType::LINK;

		bool canEdgePan = isGraphDrag && canvasState.m_WasDragged;

		if (canEdgePan)
		{
			canEdgePan = ImGui::IsMouseDown(ImGuiMouseButton_Left);
		}

		if (canEdgePan)
		{
			canEdgePan = ImGui::IsMousePosValid();
		}

		if (!canEdgePan)
		{
			canvasState.m_EdgeZoneSeconds = {};

			return;
		}

		const core::Vec2 low = canvasState.m_ScreenOrigin;
		const core::Vec2 high = low + canvasState.m_ScreenSize;
		const f32 seconds = std::min(io.DeltaTime, ui::EDGE_PAN_MAX_FRAME_SECONDS);
		core::Vec2& zoneSeconds = canvasState.m_EdgeZoneSeconds;
		const f32 zone = ScaledPixels(canvasState.m_View, ui::EDGE_PAN_ZONE);
		const core::Vec2 depth =
		{
			.x = EdgePanDepth(mouseScreen.x, low.x, high.x, zone, seconds, zoneSeconds.x),
			.y = EdgePanDepth(mouseScreen.y, low.y, high.y, zone, seconds, zoneSeconds.y),
		};

		// The graph moves away from the edge, so that the view moves toward it.
		const f32 speed = ScaledPixels(canvasState.m_View, ui::EDGE_PAN_SPEED);
		PanByScreenDelta(canvasState, depth * (-speed * seconds));
	}

	// Reports a right click (a right release without a drag) on what is hovered; an unselected node becomes selected.
	void RequestContextMenu(ui::CanvasState& canvasState, core::Vec2 mouseWorld, ui::CanvasEvents& events)
	{
		events.m_IsContextMenuRequested = true;
		events.m_ClickWorldPosition = mouseWorld;
		events.m_ContextMenuNode = canvasState.m_HoveredNode;
		events.m_ContextMenuSocket = canvasState.m_HoveredValueSocket;
		events.m_ContextMenuComponent = canvasState.m_HoveredValueComponent;

		if (canvasState.m_HoveredNode != ui::INVALID_INDEX &&
			!canvasState.m_IsNodeSelected[canvasState.m_HoveredNode])
		{
			SelectSingleNode(canvasState, canvasState.m_HoveredNode);
			events.m_HasSelectionChanged = true;
		}
	}

	// The selection operation a click on a node asks for, from the held modifier keys.
	ui::NodeClickOp NodeClickOpFromKeys(const ImGuiIO& io)
	{
		if (io.KeyCtrl && io.KeyShift)
		{
			return ui::NodeClickOp::SET_ACTIVE;
		}

		if (io.KeyShift)
		{
			return ui::NodeClickOp::ADD;
		}

		return io.KeyCtrl ? ui::NodeClickOp::TOGGLE : ui::NodeClickOp::SELECT_ONLY;
	}

	ui::BoxSelectOp BoxSelectOpFromKeys(const ImGuiIO& io)
	{
		if (io.KeyCtrl)
		{
			return ui::BoxSelectOp::INVERT;
		}

		if (io.KeyShift)
		{
			return ui::BoxSelectOp::ADD;
		}

		return io.KeyAlt ? ui::BoxSelectOp::REMOVE : ui::BoxSelectOp::REPLACE;
	}

	// Whether an item is selected while a box select runs, from what was selected at the press and what the box covers.
	bool IsSelectedByBox(ui::BoxSelectOp op, bool wasSelected, bool isCovered)
	{
		switch (op)
		{
			case ui::BoxSelectOp::ADD: return wasSelected || isCovered;
			case ui::BoxSelectOp::INVERT: return wasSelected != isCovered;
			case ui::BoxSelectOp::REMOVE: return wasSelected && !isCovered;
			default: return isCovered;
		}
	}

	// Starts a drag that holds row indices of the drawn view: CancelStaleDrag compares what is recorded here.
	void BeginGraphDrag(ui::CanvasState& canvasState, const ui::GraphView& graphView, ui::DragType type)
	{
		canvasState.m_DragType = type;
		canvasState.m_DragRevision = graphView.m_Revision;
		canvasState.m_DragSocketCount = static_cast<u32>(graphView.m_Sockets.size());
		canvasState.m_DragLinkCount = static_cast<u32>(graphView.m_Links.size());
		canvasState.m_IsDragChangeExpected = true;
	}

	// The left button went down on the hovered node. A plain or Shift press selects at once; Ctrl waits for the release
	// (toggle) or for a drag (add).
	void PressNode(ui::CanvasState& canvasState, const ui::GraphView& graphView, ui::NodeClickOp op, ui::CanvasEvents& events)
	{
		const u32 node = canvasState.m_HoveredNode;

		if (op == ui::NodeClickOp::SET_ACTIVE)
		{
			events.m_NewActiveNode = node;
			canvasState.m_ActiveNode = node;

			if (!canvasState.m_IsNodeSelected[node])
			{
				// outside the selection the gesture only picks the previewed node: there is nothing to drag
				return;
			}
		}
		else if (op == ui::NodeClickOp::ADD)
		{
			canvasState.m_IsNodeSelected.Set(node);
			events.m_HasSelectionChanged = true;
		}
		else if (op == ui::NodeClickOp::SELECT_ONLY && !canvasState.m_IsNodeSelected[node])
		{
			SelectSingleNode(canvasState, node);
			events.m_HasSelectionChanged = true;
		}

		canvasState.m_NodeClickOp = op;
		canvasState.m_PressedNode = node;
		BeginGraphDrag(canvasState, graphView, ui::DragType::MOVE);
	}

	// The press on a node ended without a drag.
	void ClickNode(ui::CanvasState& canvasState, ui::CanvasEvents& events)
	{
		const u32 node = canvasState.m_PressedNode;

		if (canvasState.m_NodeClickOp == ui::NodeClickOp::SELECT_ONLY)
		{
			// a click on one of several selected nodes keeps just that node
			SelectSingleNode(canvasState, node);

			events.m_HasSelectionChanged = true;
		}
		else if (canvasState.m_NodeClickOp == ui::NodeClickOp::TOGGLE)
		{
			canvasState.m_IsNodeSelected.Toggle(node);
			events.m_HasSelectionChanged = true;
		}
	}

	// A press on a value field selects its node, so that the Inspector shows what is being edited. A selected node keeps
	// the selection as it is; with Shift or Ctrl the node is added to it.
	void SelectPressedValueNode(ui::CanvasState& canvasState, u32 node, bool isAdding, ui::CanvasEvents& events)
	{
		const u32 selectionSize = canvasState.m_IsNodeSelected.Size();

		if (node >= selectionSize || canvasState.m_IsNodeSelected[node])
		{
			return;
		}

		if (!isAdding)
		{
			ui::ClearSelection(canvasState);
		}

		canvasState.m_IsNodeSelected.Set(node);
		events.m_HasSelectionChanged = true;
	}

	// A left press on empty canvas; the caller has set where the drag began.
	void BeginBoxSelect(
		ui::CanvasState& canvasState,
		const ui::GraphView& graphView,
		ui::BoxSelectOp op,
		ui::CanvasEvents& events
	)
	{
		canvasState.m_BoxSelectOp = op;
		canvasState.m_BoxBaseNodes = canvasState.m_IsNodeSelected;
		canvasState.m_BoxBaseFrames = canvasState.m_IsFrameSelected;
		canvasState.m_BoxBaseLink = canvasState.m_LinkSelection;
		canvasState.m_PressedLink = canvasState.m_HoveredLink;

		if (op == ui::BoxSelectOp::REPLACE)
		{
			ui::ClearSelection(canvasState);
			events.m_HasSelectionChanged = true;
		}

		BeginGraphDrag(canvasState, graphView, ui::DragType::BOX_SELECT);
	}

	// Types whose fields hold a number that is dragged and typed (a vector has one field per component).
	bool IsNumberType(ui::SocketType type)
	{
		return type == ui::SocketType::FLOAT || type == ui::SocketType::INT || type == ui::SocketType::VECTOR;
	}

	// The value of the field being edited, `socket` its socket.
	void ReportValue(ui::CanvasState& canvasState, u32 socket, f32 value, ui::CanvasEvents& events)
	{
		events.m_EditedValueSocket = socket;
		events.m_EditedValueComponent = canvasState.m_ValueEdit.m_Component;
		events.m_EditedValue = value;
		canvasState.m_ValueEdit.m_IsOwnChangePending = true;
	}

	// Escape or a right click takes the running drag back: nothing moves or connects, a box select gives back the earlier
	// selection and a value drag reports the value it began with.
	void CancelDrag(ui::CanvasState& canvasState, const ui::GraphView& graphView, ui::CanvasEvents& events)
	{
		if (canvasState.m_DragType == ui::DragType::VALUE)
		{
			const ui::ValueFieldEdit& edit = canvasState.m_ValueEdit;

			const std::size_t socketCount = graphView.m_Sockets.size();
			const bool isDragOfKnownSocket = edit.m_Type == ui::ValueEditType::DRAG && edit.m_Socket < socketCount;
			f32 currentValue = edit.m_StartValue;

			if (isDragOfKnownSocket)
			{
				currentValue = ui::SocketComponent(graphView.m_Sockets[edit.m_Socket], edit.m_Component);
			}

			if (isDragOfKnownSocket && currentValue != edit.m_StartValue)
			{
				ReportValue(canvasState, edit.m_Socket, edit.m_StartValue, events);
			}

			ui::EndValueEdit(canvasState);
		}

		if (canvasState.m_DragType == ui::DragType::BOX_SELECT)
		{
			canvasState.m_IsNodeSelected = canvasState.m_BoxBaseNodes;
			canvasState.m_IsFrameSelected = canvasState.m_BoxBaseFrames;
			canvasState.m_LinkSelection = canvasState.m_BoxBaseLink;
			events.m_HasSelectionChanged = true;
		}

		ui::EndDrag(canvasState);
	}

	// The left button is held on a value field: numbers follow the horizontal drag; a release without a drag toggles a
	// bool or opens the colour picker.
	void UpdateValueDrag(
		ui::CanvasState& canvasState,
		const ui::GraphView& graphView,
		core::Vec2 mouseScreen,
		ui::CanvasEvents& events
	)
	{
		ui::ValueFieldEdit& edit = canvasState.m_ValueEdit;

		if (edit.m_Type != ui::ValueEditType::DRAG)
		{
			canvasState.m_DragType = ui::DragType::NONE;

			return;
		}

		const u32 socketIndex = edit.m_Socket;
		const ui::SocketRow& socket = graphView.m_Sockets[socketIndex];
		const bool isNumber = IsNumberType(socket.m_Type);
		const core::Vec2 fromStart = mouseScreen - canvasState.m_DragStart;

		if (isNumber ? std::fabs(fromStart.x) > DragThreshold(canvasState)
			: IsPastClickThreshold(canvasState, fromStart))
		{
			canvasState.m_WasDragged = true;
		}

		if (isNumber && canvasState.m_WasDragged)
		{
			const bool isWholeNumber = socket.m_Type == ui::SocketType::INT;
			const f32 valuePerPixel = isWholeNumber ? ui::INT_VALUE_PER_PIXEL : ui::FLOAT_VALUE_PER_PIXEL;
			edit.m_DragPixels += (mouseScreen.x - edit.m_DragMouseX) * ui::ValueDragSpeedFactor(ImGui::GetIO().KeyShift);

			edit.m_DragMouseX = mouseScreen.x;
			const f32 unrounded = edit.m_StartValue + edit.m_DragPixels * valuePerPixel;
			const f32 value = isWholeNumber ? std::round(unrounded) : unrounded;

			if (value != ui::SocketComponent(socket, edit.m_Component))
			{
				ReportValue(canvasState, socketIndex, value, events);
			}
		}

		ImGui::SetMouseCursor(isNumber ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_Hand);

		if (ImGui::IsMouseDown(ImGuiMouseButton_Left))
		{
			return;
		}

		const bool isClick = !canvasState.m_WasDragged;

		if (isClick && socket.m_Type == ui::SocketType::BOOL)
		{
			ReportValue(canvasState, socketIndex, socket.m_Value > 0.5f ? 0.0f : 1.0f, events);
		}

		ui::EndValueEdit(canvasState);

		if (isClick && socket.m_Type == ui::SocketType::COLOR)
		{
			ui::BeginValueEdit(canvasState, graphView, socketIndex, ui::ValueEditType::COLOR_PICKER);
		}
	}

	void FormatValueText(char* text, std::size_t capacity, const ui::SocketRow& socket, u32 component)
	{
		if (socket.m_Type == ui::SocketType::INT)
		{
			std::snprintf(text, capacity, "%d", ui::SocketValueToInteger(socket.m_Value));
		}
		else
		{
			std::snprintf(text, capacity, "%.7g", static_cast<double>(ui::SocketComponent(socket, component)));
		}
	}

	// Reports the typed text as the socket's value when all of it is a number that differs from what the input started with.
	void ReportTypedValue(ui::CanvasState& canvasState, const ui::SocketRow& socket, ui::CanvasEvents& events)
	{
		const ui::ValueFieldEdit& edit = canvasState.m_ValueEdit;
		char unchangedText[sizeof(edit.m_Text)];
		FormatValueText(unchangedText, sizeof(unchangedText), socket, edit.m_Component);
		char* textEnd = nullptr;
		const f32 parsed = std::strtof(edit.m_Text, &textEnd);
		const bool isParsedFinite = std::isfinite(parsed);
		const bool isTextChanged = std::strcmp(edit.m_Text, unchangedText) != 0;
		// "1/3" or "2*3" is not the number it starts with
		const bool isWholeText = textEnd[std::strspn(textEnd, " ")] == '\0';
		const bool isNewNumber = textEnd != edit.m_Text && isWholeText && isParsedFinite && isTextChanged;

		if (isNewNumber)
		{
			// a whole number is cut to the i32 range, as the field shows it
			const f32 reported =
				socket.m_Type == ui::SocketType::INT ? static_cast<f32>(ui::SocketValueToInteger(std::round(parsed))) : parsed;

			ReportValue(canvasState, edit.m_Socket, reported, events);
		}
	}

	// Returns false when the typed input is finished: Enter commits the text, Escape drops it.
	bool DrawValueTextInput(ui::CanvasState& canvasState, const ui::SocketRow& socket, ui::CanvasEvents& events)
	{
		ui::ValueFieldEdit& edit = canvasState.m_ValueEdit;

		if (ImGui::IsWindowAppearing())
		{
			FormatValueText(edit.m_Text, sizeof(edit.m_Text), socket, edit.m_Component);
			ImGui::SetKeyboardFocusHere();
		}

		const bool isWholeNumber = socket.m_Type == ui::SocketType::INT;
		const ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue |
			ImGuiInputTextFlags_AutoSelectAll |
			(isWholeNumber ? ImGuiInputTextFlags_CharsDecimal : ImGuiInputTextFlags_CharsScientific);

		ImGui::SetNextItemWidth(ScaledPixels(canvasState.m_View, VALUE_INPUT_WIDTH));
		const bool isEntered = ImGui::InputText("##value", edit.m_Text, sizeof(edit.m_Text), flags);
		ui::RecordWidget(canvasState.m_Widgets, "CanvasDraw/InputText/##value");
		ui::ItemTooltip("Type a value and press Enter to apply it, or Escape to cancel.");

		if (!isEntered)
		{
			return !ImGui::IsKeyPressed(ImGuiKey_Escape, false);
		}

		ReportTypedValue(canvasState, socket, events);

		return false;
	}

	void DrawValueColorPicker(ui::CanvasState& canvasState, const ui::SocketRow& socket, ui::CanvasEvents& events)
	{
		f32 channels[3] = { socket.m_Color.r, socket.m_Color.g, socket.m_Color.b };
		ImGui::SetNextItemWidth(ScaledPixels(canvasState.m_View, VALUE_PICKER_WIDTH));
		const ui::ValueDragInput dragInput = ui::BeginValueDragWidget();
		const bool isAboveOne = ui::HasChannelAboveOne(socket.m_Color);
		const ImGuiColorEditFlags rangeFlag = isAboveOne ? ImGuiColorEditFlags_HDR : ImGuiColorEditFlags_None;
		const bool isPicked = ImGui::ColorPicker3("##color", channels, ImGuiColorEditFlags_Float | rangeFlag);
		ui::RecordWidget(canvasState.m_Widgets, "CanvasDraw/ColorPicker3/##color");
		ui::EndValueDragWidget(dragInput);
		ui::ItemTooltip("Choose a color for this input.");

		if (isPicked)
		{
			events.m_EditedColorSocket = canvasState.m_ValueEdit.m_Socket;
			events.m_EditedColor = ui::PickedColor(channels, socket.m_Color.a);
			canvasState.m_ValueEdit.m_IsOwnChangePending = true;
		}
	}

	// A typed input and a colour picker live in a popup.
	bool IsPopupValueEdit(const ui::ValueFieldEdit& edit)
	{
		return edit.m_Type == ui::ValueEditType::TEXT_INPUT ||
			edit.m_Type == ui::ValueEditType::COLOR_PICKER;
	}

	// A popup edit whose popup was closed from outside, such as by a click elsewhere: only Escape drops what was typed.
	void EndPopupEditClosedFromOutside(ui::CanvasState& canvasState, const ui::GraphView& graphView, ui::CanvasEvents& events)
	{
		const ui::ValueFieldEdit& edit = canvasState.m_ValueEdit;

		if (edit.m_Type == ui::ValueEditType::TEXT_INPUT)
		{
			const bool isEscapePressed = ImGui::IsKeyPressed(ImGuiKey_Escape, false);

			if (!isEscapePressed)
			{
				ReportTypedValue(canvasState, graphView.m_Sockets[edit.m_Socket], events);
			}
		}

		ui::EndValueEdit(canvasState);
	}

	// The popup of a typed input or a colour picker, under its field. It closes when the edit ends, and a click outside
	// it ends the edit, keeping what was typed.
	void DrawValuePopup(ui::CanvasState& canvasState, const ui::GraphView& graphView, ui::CanvasEvents& events)
	{
		ui::ValueFieldEdit& edit = canvasState.m_ValueEdit;
		bool isPopupEdit = IsPopupValueEdit(edit);
		bool hasValueField = false;

		if (isPopupEdit)
		{
			hasValueField = ui::HasValueField(canvasState, graphView, edit.m_Socket);
		}

		if (isPopupEdit && !hasValueField)
		{
			ui::EndValueEdit(canvasState);
			isPopupEdit = false;
		}

		if (isPopupEdit && edit.m_IsPopupOpenRequested)
		{
			const ui::Rect field = ui::ValueFieldRect(canvasState, edit.m_Socket, edit.m_Component);
			ImGui::SetNextWindowPos(ToImVec2
			(
				ui::WorldToScreen(canvasState.m_View, canvasState.m_ScreenOrigin, { .x = field.min.x, .y = field.max.y })
			));

			ImGui::OpenPopup(VALUE_POPUP_NAME);
			edit.m_IsPopupOpenRequested = false;
		}

		if (!ImGui::BeginPopup(VALUE_POPUP_NAME))
		{
			if (isPopupEdit)
			{
				EndPopupEditClosedFromOutside(canvasState, graphView, events);
			}

			return;
		}

		bool isOpen = isPopupEdit;

		if (edit.m_Type == ui::ValueEditType::TEXT_INPUT)
		{
			isOpen = DrawValueTextInput(canvasState, graphView.m_Sockets[edit.m_Socket], events);
		}
		else if (edit.m_Type == ui::ValueEditType::COLOR_PICKER)
		{
			DrawValueColorPicker(canvasState, graphView.m_Sockets[edit.m_Socket], events);
		}

		if (!isOpen)
		{
			ImGui::CloseCurrentPopup();

			if (isPopupEdit)
			{
				ui::EndValueEdit(canvasState);
			}
		}

		ImGui::EndPopup();
	}

	const char* ValueFieldTooltip(ui::SocketType type)
	{
		switch (type)
		{
			case ui::SocketType::FLOAT:
			case ui::SocketType::INT:
			case ui::SocketType::VECTOR:
				return "Drag left or right to change (Shift: finer), double-click to type, right-click to reset.";
			case ui::SocketType::BOOL: return "Click to switch on or off; right-click to reset.";
			case ui::SocketType::COLOR: return "Click to pick a colour; right-click to reset.";
			default: return "Change this value in the Inspector; right-click to reset.";
		}
	}

	// State of one DrawCanvas call shared by its input and draw phases.
	struct CanvasFrame
	{
		CanvasFrame(
			ui::CanvasState& state,
			const ui::GraphView& graph,
			const ui::CanvasOptions& options,
			ui::CanvasEvents& events,
			ImGuiIO& io
		)
			: m_State(state)
			, m_Graph(graph)
			, m_Options(options)
			, m_Events(events)
			, m_Io(io)
		{
		}

		ui::CanvasState& m_State;
		const ui::GraphView& m_Graph;
		const ui::CanvasOptions& m_Options;
		ui::CanvasEvents& m_Events;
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

	// Sizes the canvas, places its invisible button and reads whether it is hovered or focused.
	void BeginCanvasItem(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		frame.m_Origin = ImGui::GetCursorScreenPos();
		ImVec2 canvasSize = ImGui::GetContentRegionAvail();
		canvasSize.x = std::max(canvasSize.x, 64.0f);
		canvasSize.y = std::max(canvasSize.y, 64.0f);
		frame.m_Size = canvasSize;
		canvasState.m_ScreenOrigin = FromImVec2(frame.m_Origin);
		canvasState.m_ScreenSize = FromImVec2(canvasSize);

		ImGui::InvisibleButton
		(
			"##node_canvas",
			canvasSize,
			ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle
		);

		ui::RecordWidget(canvasState.m_Widgets, "CanvasDraw/InvisibleButton/##node_canvas");
		frame.m_Hovered = ImGui::IsItemHovered();
		// A right press closes an open popup; it must still reach the canvas.
		frame.m_IsHoveredBelowPopup = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup);

		frame.m_IsFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) || frame.m_Hovered;
	}

	// Drops stale drags, lays the cards out, refreshes the stats and applies a pending fit.
	void PrepareCanvasLayout(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;
		ui::CancelStaleDrag(canvasState, graphView);
		ui::ComputeLayout(canvasState, graphView);

		// A selection that no longer holds is forgotten, so that it cannot come back later.
		if (ui::SelectedLink(canvasState, graphView) == ui::INVALID_INDEX)
		{
			canvasState.m_LinkSelection = {};
		}

		canvasState.m_Stats.m_NodeCount = static_cast<u32>(graphView.m_Nodes.size());
		canvasState.m_Stats.m_LinkCount = static_cast<u32>(graphView.m_Links.size());

		if (canvasState.m_IsFitPending)
		{
			ui::FitView(canvasState, graphView, false);

			const bool hasNodes = !graphView.m_Nodes.empty();

			if (canvasState.m_View.m_Zoom < canvasState.m_InitialMinZoom && hasNodes)
			{
				canvasState.m_View.m_Zoom = canvasState.m_InitialMinZoom;
				canvasState.m_View =
					ui::CenterViewOn(canvasState.m_View, canvasState.m_ScreenSize, ui::RectCenter(canvasState.m_Bounds));
			}

			canvasState.m_IsFitPending = false;
		}
	}

	// Reads the mouse position and which overlay (minimap or a button) it is over.
	void ComputeOverlayHits(CanvasFrame& frame)
	{
		const ui::CanvasOptions& options = frame.m_Options;

		// Without a mouse position (the window lost focus, and Dear ImGui released the buttons too) a drag ends where the
		// cursor was last seen, not at the -FLT_MAX that stands for none.
		if (ImGui::IsMousePosValid())
		{
			frame.m_State.m_LastMouseScreen = FromImVec2(frame.m_Io.MousePos);
		}

		frame.m_MouseScreen = frame.m_State.m_LastMouseScreen;
		frame.m_Overlays = ComputeOverlayRects(frame.m_State, options);
		const OverlayRects& overlays = frame.m_Overlays;
		const core::Vec2 mouseScreen = frame.m_MouseScreen;
		frame.m_IsOverMinimap = options.m_ShowMinimap && ui::ContainsPoint(overlays.m_Minimap, mouseScreen);

		frame.m_IsOverZoomIn = options.m_ShowOverlays && ui::ContainsPoint(overlays.m_ZoomInButton, mouseScreen);

		frame.m_IsOverZoomOut = options.m_ShowOverlays && ui::ContainsPoint(overlays.m_ZoomOutButton, mouseScreen);

		frame.m_IsOverFitButton = options.m_ShowOverlays && ui::ContainsPoint(overlays.m_FitButton, mouseScreen);

		frame.m_IsOverOverlay =
			frame.m_IsOverMinimap || frame.m_IsOverZoomIn || frame.m_IsOverZoomOut || frame.m_IsOverFitButton;
	}

	// Pans and zooms from the wheel and a touchpad, pans at the canvas edge, and bounds the view.
	void ApplyWheelNavigation(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ImGuiIO& io = frame.m_Io;
		const core::Vec2 mouseScreen = frame.m_MouseScreen;
		// --- touchpad pan -----------------------------------------------------------------------------------------
		core::Vec2 wheelPan = canvasState.m_WheelPan;
		f32 wheelZoom = canvasState.m_WheelZoom;

		if (!canvasState.m_HasWheelFrameTotals)
		{
			wheelPan = canvasState.m_DoesWheelPan ? core::Vec2{ .x = io.MouseWheelH, .y = io.MouseWheel } : core::Vec2{};
			wheelZoom = canvasState.m_DoesWheelPan ? 0.0f : io.MouseWheel;
		}

		const bool hasWheelPan = wheelPan.x != 0.0f || wheelPan.y != 0.0f;

		if (frame.m_Hovered && hasWheelPan && !frame.m_IsOverMinimap)
		{
			// Dear ImGui counts both axes so that the content follows the sign of the wheel.
			PanByScreenDelta(canvasState, wheelPan * ScaledPixels(canvasState.m_View, TOUCHPAD_PAN_PIXELS_PER_NOTCH));
		}

		// --- zoom -------------------------------------------------------------------------------------------------
		if (frame.m_Hovered && wheelZoom != 0.0f && !frame.m_IsOverMinimap)
		{
			canvasState.m_View = ui::ZoomAtCursor(canvasState.m_View, canvasState.m_ScreenOrigin, mouseScreen, wheelZoom);
		}

		// Before the cursor's world position is read, so that what is being dragged stays with the cursor.
		PanAtCanvasEdge(canvasState, frame.m_Io, mouseScreen);

		// Bounded before the frame reads it, whoever set it (the caller, a fit, the wheel, an edge pan).
		canvasState.m_View = ui::ClampViewPan(canvasState.m_View);
	}

	// Reads the cursor's world position and whether no drag blocks hover.
	void ComputePointerWorld(CanvasFrame& frame)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		frame.m_MouseWorld = ui::ScreenToWorld(canvasState.m_View, canvasState.m_ScreenOrigin, frame.m_MouseScreen);

		frame.m_IsIdle = canvasState.m_DragType == ui::DragType::NONE ||
			canvasState.m_DragType == ui::DragType::LINK ||
			(canvasState.m_DragType == ui::DragType::RIGHT_BUTTON && !canvasState.m_WasDragged);
	}

	// What the painter keeps of the view. Again after the input of the frame, which can move or zoom it.
	void SetPainterView(Painter& painter, const CanvasFrame& frame)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		painter.m_Zoom = ui::PixelsPerWorldUnit(canvasState.m_View); // screen pixels per world unit
		painter.m_IsLowZoomLod = frame.m_Options.m_IsLowZoomLodEnabled && painter.m_Zoom < ui::CANVAS_LOD_LOW_ZOOM;
		painter.m_VisibleWorldRect = ui::VisibleWorldRect(canvasState.m_View, canvasState.m_ScreenSize);
	}

	// Fills the painter that every draw helper of this frame uses.
	void InitializePainter(Painter& painter, const CanvasFrame& frame, ImDrawList* drawList)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		painter.m_DrawList = drawList;
		painter.m_State = &frame.m_State;
		painter.m_Graph = &frame.m_Graph;
		painter.m_Fonts = frame.m_Options.m_Context ? &ui::GetFonts(*frame.m_Options.m_Context)
			: &ui::GetFonts();

		painter.m_Origin = canvasState.m_ScreenOrigin;
		SetPainterView(painter, frame);
		painter.m_TimeSeconds = static_cast<f32>(ImGui::GetTime());
		painter.m_MousePosition = frame.m_Io.MousePos;

		if (frame.m_Options.m_Gpu.m_DrawCallback != nullptr)
		{
			painter.m_GpuScene = &frame.m_State.m_GpuScene;
			painter.m_GpuOptions = &frame.m_Options.m_Gpu;
		}
	}

	// Finds the socket, node, value field, frame and link under the cursor.
	void UpdateHover(CanvasFrame& frame, const Painter& painter)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;
		const core::Vec2 mouseWorld = frame.m_MouseWorld;
		const core::Vec2 mouseScreen = frame.m_MouseScreen;
		// --- hover ------------------------------------------------------------------------------------------------
		canvasState.m_HoveredNode = ui::INVALID_INDEX;
		canvasState.m_HoveredSocket = ui::INVALID_INDEX;
		canvasState.m_HoveredLink = ui::INVALID_INDEX;
		canvasState.m_HoveredFrame = ui::INVALID_INDEX;
		canvasState.m_HoveredValueSocket = ui::INVALID_INDEX;
		canvasState.m_HoveredValueComponent = 0;

		if (!(frame.m_Hovered && frame.m_IsIdle && !frame.m_IsOverOverlay))
		{
			return;
		}

		const f32 socketRadius = std::max(ui::SOCKET_HIT_RADIUS * 0.8f, painter.Px(MIN_SOCKET_HIT_PIXELS) / painter.m_Zoom);

		if (frame.m_Options.m_IsHitGridEnabled)
		{
			// cards, frames and (on the first link test) links of the part of the canvas on screen, for the tests below
			ui::BuildHitGrid
			(
				canvasState,
				graphView,
				painter.m_VisibleWorldRect,
				socketRadius,
				(painter.Px(LINK_HOVER_DISTANCE) + LINK_GRID_SLACK_PIXELS) / painter.m_Zoom
			);
		}
		else
		{
			// no stale entries of an earlier frame: the tests below fall back to brute force
			ui::InvalidateHitGrid(canvasState.m_HitGrid);
		}

		canvasState.m_HoveredSocket = ui::HitTestSocket(canvasState, graphView, mouseWorld, socketRadius);

		canvasState.m_HoveredNode = ui::HitTestNode(canvasState, graphView, mouseWorld);

		if (canvasState.m_DragType == ui::DragType::LINK)
		{
			canvasState.m_HoveredSocket =
				ui::LinkTargetSocket(canvasState, graphView, canvasState.m_HoveredSocket, canvasState.m_LinkSourceSocket);
		}

		const bool isDragPastClickThreshold = IsPastClickThreshold(canvasState, mouseScreen - canvasState.m_DragStart);

		if (canvasState.m_HoveredSocket != ui::INVALID_INDEX)
		{
			canvasState.m_HoveredNode = canvasState.m_SocketOwnerNodes[canvasState.m_HoveredSocket];
		}
		else if (canvasState.m_DragType != ui::DragType::LINK)
		{
			// a card without its values is moved by a drag: nobody can aim at a number that is not drawn, or miss it
			if (!painter.m_IsLowZoomLod)
			{
				canvasState.m_HoveredValueSocket =
					ui::HitTestValueField(canvasState, graphView, mouseWorld, &canvasState.m_HoveredValueComponent);
			}
		}
		else if (canvasState.m_WasDragged || isDragPastClickThreshold)
		{
			// Over a card's body the live link snaps to the socket a release connects.
			canvasState.m_HoveredSocket = HoveredBodyDropSocket(canvasState, graphView);
		}

		if (canvasState.m_HoveredNode == ui::INVALID_INDEX)
		{
			canvasState.m_HoveredFrame = ui::HitTestFrameHeader(canvasState, graphView, mouseWorld);

			if (canvasState.m_HoveredFrame == ui::INVALID_INDEX &&
				canvasState.m_DragType == ui::DragType::NONE)
			{
				canvasState.m_HoveredLink = FindHoveredLink(painter, canvasState, mouseWorld);
			}
		}
	}

	// Decides whether a drag is cancelled (a request, Escape or a right click) and cancels it.
	void UpdateDragCancel(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		// --- cancel -----------------------------------------------------------------------------------------------
		// A requested cancel lasts while the left button is still down, and for the frames its queued events need.
		frame.m_IsCancelRequested = canvasState.m_DragCancelFrame != ui::NO_DRAG_CANCEL &&
			(ImGui::IsMouseDown(ImGuiMouseButton_Left) ||
			 ImGui::GetFrameCount() - canvasState.m_DragCancelFrame <= ui::DRAG_CANCEL_SETTLE_FRAMES);

		if (!frame.m_IsCancelRequested)
		{
			canvasState.m_DragCancelFrame = ui::NO_DRAG_CANCEL;
		}

		// The right button of a right drag is that drag itself, so only Escape cancels it. A request leaves a pan alone:
		// the gesture that asked for it pans with the middle button.
		frame.m_IsDragCancelled = canvasState.m_DragType != ui::DragType::NONE &&
			((frame.m_IsCancelRequested && canvasState.m_DragType != ui::DragType::PAN &&
			  canvasState.m_DragType != ui::DragType::RIGHT_BUTTON) ||
			 ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
			 (canvasState.m_DragType != ui::DragType::RIGHT_BUTTON &&
			 	ImGui::IsMouseClicked(ImGuiMouseButton_Right)));

		if (frame.m_IsDragCancelled)
		{
			CancelDrag(canvasState, frame.m_Graph, frame.m_Events);
			// the cards of a cancelled move are drawn where they were
			ui::ComputeLayout(canvasState, frame.m_Graph);
		}
	}

	// A left press on a socket: starts a link drag, or picks up the end of the link feeding it.
	void BeginSocketPress(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		CORE_ASSERT(canvasState.m_HoveredSocket < canvasState.m_SocketInputLinks.size());
		BeginGraphDrag(canvasState, frame.m_Graph, ui::DragType::LINK);
		canvasState.m_LinkSourceSocket = canvasState.m_HoveredSocket;
		canvasState.m_DetachedLink = ui::INVALID_INDEX;
		canvasState.m_BreakSocket = IsBreakClickHeld(frame.m_Io) ? canvasState.m_HoveredSocket : ui::INVALID_INDEX;
		const u32 feedingLink = canvasState.m_SocketInputLinks[canvasState.m_HoveredSocket];

		if (feedingLink != ui::INVALID_INDEX) // picking up the end of an existing link: drag its source instead
		{
			canvasState.m_DetachedLink = feedingLink;
			canvasState.m_LinkSourceSocket = frame.m_Graph.m_Links[feedingLink].m_FromSocket;
		}
	}

	// A left press on a value field: selects its node and starts a value drag when it is editable.
	void BeginValueFieldPress(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;
		// A press on a value field never moves the node and never starts a box select.
		const u32 socket = canvasState.m_HoveredValueSocket;
		CORE_ASSERT(socket < graphView.m_Sockets.size());
		SelectPressedValueNode
		(
			canvasState,
			canvasState.m_SocketOwnerNodes[socket],
			frame.m_Io.KeyShift || frame.m_Io.KeyCtrl,
			frame.m_Events
		);

		if (ui::IsValueFieldEditable(graphView.m_Sockets[socket].m_Type))
		{
			ui::BeginValueEdit(canvasState, graphView, socket, ui::ValueEditType::DRAG, canvasState.m_HoveredValueComponent);

			canvasState.m_ValueEdit.m_DragMouseX = frame.m_MouseScreen.x;
			canvasState.m_DragType = ui::DragType::VALUE;
		}
	}

	// A left press on a frame header: selects the frame with its children and starts moving them.
	void BeginFramePress(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;

		if (!frame.m_Io.KeyShift && !frame.m_Io.KeyCtrl)
		{
			ui::ClearSelection(canvasState);
		}

		SelectFrameWithChildren(canvasState, frame.m_Graph, canvasState.m_HoveredFrame);
		canvasState.m_PressedNode = ui::INVALID_INDEX;
		canvasState.m_PressedFrame = canvasState.m_HoveredFrame;
		BeginGraphDrag(canvasState, frame.m_Graph, ui::DragType::MOVE);
		frame.m_Events.m_HasSelectionChanged = true;
	}

	// A left press on the canvas: an overlay button, a socket, a value field, a card, a frame or empty canvas.
	void BeginLeftPress(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		canvasState.m_DragStart = frame.m_MouseScreen;
		canvasState.m_DragStartWorld = frame.m_MouseWorld;
		canvasState.m_WasDragged = false;
		canvasState.m_DragDelta = {};

		if (frame.m_IsOverZoomIn || frame.m_IsOverZoomOut)
		{
			canvasState.m_View = ui::ZoomAtCursor
			(
				canvasState.m_View,
				canvasState.m_ScreenOrigin,
				canvasState.m_ScreenOrigin + canvasState.m_ScreenSize * 0.5f,
				frame.m_IsOverZoomIn ? ZOOM_BUTTON_STEPS : -ZOOM_BUTTON_STEPS
			);
		}
		else if (frame.m_IsOverFitButton)
		{
			ui::FitView(canvasState, frame.m_Graph, false);
		}
		else if (frame.m_IsOverMinimap)
		{
			canvasState.m_MinimapWorld =
				MinimapShownWorld(canvasState, ui::VisibleWorldRect(canvasState.m_View, canvasState.m_ScreenSize));

			canvasState.m_DragType = ui::DragType::MINIMAP;
		}
		else if (canvasState.m_HoveredSocket != ui::INVALID_INDEX)
		{
			BeginSocketPress(frame);
		}
		else if (canvasState.m_HoveredValueSocket != ui::INVALID_INDEX)
		{
			BeginValueFieldPress(frame);
		}
		else if (canvasState.m_HoveredNode != ui::INVALID_INDEX)
		{
			PressNode(canvasState, frame.m_Graph, NodeClickOpFromKeys(frame.m_Io), frame.m_Events);
		}
		else if (canvasState.m_HoveredFrame != ui::INVALID_INDEX)
		{
			BeginFramePress(frame);
		}
		else
		{
			BeginBoxSelect(canvasState, frame.m_Graph, BoxSelectOpFromKeys(frame.m_Io), frame.m_Events);
		}
	}

	// The double clicks of the left button: empty canvas reports a click position, a number field starts typing.
	void HandleLeftDoubleClick(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;

		const bool isOnNothing = canvasState.m_HoveredNode == ui::INVALID_INDEX &&
			canvasState.m_HoveredSocket == ui::INVALID_INDEX && canvasState.m_HoveredFrame == ui::INVALID_INDEX &&
			canvasState.m_HoveredLink == ui::INVALID_INDEX;

		// With Space held the button pans.
		if (frame.m_IsLeftDoubleClicked && isOnNothing && !frame.m_IsOverOverlay && !frame.m_IsSpaceHeld)
		{
			frame.m_Events.m_WasEmptyDoubleClicked = true;
			frame.m_Events.m_ClickWorldPosition = frame.m_MouseWorld;
		}

		const bool hasDoubleClickedValueField =
			frame.m_IsLeftDoubleClicked && !frame.m_IsSpaceHeld && canvasState.m_HoveredValueSocket != ui::INVALID_INDEX;

		if (!hasDoubleClickedValueField)
		{
			return;
		}

		const bool isNumberField = IsNumberType(graphView.m_Sockets[canvasState.m_HoveredValueSocket].m_Type);

		if (isNumberField)
		{
			ui::EndValueEdit(canvasState);
			ui::BeginValueEdit
			(
				canvasState,
				graphView,
				canvasState.m_HoveredValueSocket,
				ui::ValueEditType::TEXT_INPUT,
				canvasState.m_HoveredValueComponent
			);
		}
	}

	// Mouse presses over the canvas: starts a pan, a link, a value edit, a move or a box select.
	void HandleMousePress(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		// --- mouse press ------------------------------------------------------------------------------------------
		frame.m_IsSpaceHeld = ImGui::IsKeyDown(ImGuiKey_Space);
		frame.m_IsLeftPressed = !frame.m_IsCancelRequested && ImGui::IsMouseClicked(ImGuiMouseButton_Left);

		frame.m_IsLeftDoubleClicked = !frame.m_IsCancelRequested && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);

		if (frame.m_Hovered && canvasState.m_DragType == ui::DragType::NONE)
		{
			const bool isMiddleClicked = ImGui::IsMouseClicked(ImGuiMouseButton_Middle);

			if (isMiddleClicked || (frame.m_IsLeftPressed && frame.m_IsSpaceHeld))
			{
				canvasState.m_DragType = ui::DragType::PAN;
			}
			else if (frame.m_IsLeftPressed)
			{
				BeginLeftPress(frame);
			}

			HandleLeftDoubleClick(frame);
		}
	}

	// Presses that arrive while a popup blocks hover: a box select on empty canvas, or a right-button drag.
	void HandlePressUnderPopup(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;

		// A left press that closes a popup (a menu, the add-node search) does not count as hovering the canvas. On empty
		// canvas it still starts a box select; nothing is hit-tested for hover under a popup, so it is tested here. The
		// press that closes the popup of a value only ends that edit: the selection stays.
		bool shouldStartBoxSelect = !frame.m_Hovered && frame.m_IsHoveredBelowPopup &&
			canvasState.m_DragType == ui::DragType::NONE && !frame.m_IsOverOverlay && !frame.m_IsSpaceHeld;

		if (shouldStartBoxSelect)
		{
			const bool isPopupValueEdit = IsPopupValueEdit(canvasState.m_ValueEdit);
			shouldStartBoxSelect = !isPopupValueEdit && frame.m_IsLeftPressed;
		}

		if (shouldStartBoxSelect)
		{
			shouldStartBoxSelect = ui::HitTestNode(canvasState, graphView, frame.m_MouseWorld) == ui::INVALID_INDEX;
		}

		if (shouldStartBoxSelect)
		{
			shouldStartBoxSelect = ui::HitTestFrameHeader(canvasState, graphView, frame.m_MouseWorld) == ui::INVALID_INDEX;
		}

		if (shouldStartBoxSelect)
		{
			canvasState.m_DragStart = frame.m_MouseScreen;
			canvasState.m_DragStartWorld = frame.m_MouseWorld;
			canvasState.m_WasDragged = false;
			BeginBoxSelect(canvasState, graphView, BoxSelectOpFromKeys(frame.m_Io), frame.m_Events);
		}

		// A physical right click that cancelled a drag starts nothing. A requested cancel can accompany a touch click.
		const bool isRightClicked = ImGui::IsMouseClicked(ImGuiMouseButton_Right);

		if ((!frame.m_IsDragCancelled || frame.m_IsCancelRequested) && canvasState.m_DragType == ui::DragType::NONE &&
			frame.m_IsHoveredBelowPopup && !frame.m_IsOverOverlay && isRightClicked)
		{
			canvasState.m_DragType = ui::DragType::RIGHT_BUTTON;
			canvasState.m_DragStart = frame.m_MouseScreen;
			canvasState.m_WasDragged = false;
		}
	}

	// A pan with the middle button or Space and the left button.
	void UpdatePanDrag(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		PanByScreenDelta(canvasState, FromImVec2(frame.m_Io.MouseDelta));
		ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);

		const bool isMiddleDown = ImGui::IsMouseDown(ImGuiMouseButton_Middle);

		if (!isMiddleDown && !frame.m_IsLeftButtonDown)
		{
			canvasState.m_DragType = ui::DragType::NONE;
		}
	}

	// A right-button press: a pan once it passes the click threshold, else a context menu on release.
	void UpdateRightButtonDrag(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const core::Vec2 fromStart = frame.m_MouseScreen - canvasState.m_DragStart;
		core::Vec2 panDelta = FromImVec2(frame.m_Io.MouseDelta);

		const bool isPastClickThreshold = IsPastClickThreshold(canvasState, fromStart);

		if (!canvasState.m_WasDragged && isPastClickThreshold)
		{
			canvasState.m_WasDragged = true;
			panDelta = fromStart; // nothing moved below the threshold: catch up with the cursor
		}

		if (canvasState.m_WasDragged)
		{
			PanByScreenDelta(canvasState, panDelta);
			ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
		}

		if (!ImGui::IsMouseDown(ImGuiMouseButton_Right))
		{
			if (!canvasState.m_WasDragged && frame.m_Hovered && !frame.m_IsOverOverlay)
			{
				RequestContextMenu(canvasState, frame.m_MouseWorld, frame.m_Events);
			}

			canvasState.m_DragType = ui::DragType::NONE;
		}
	}

	// The corner that a snapped move puts on the grid, before the move: of the pressed node, else of the pressed frame.
	core::Vec2 SnapCorner(const CanvasFrame& frame)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;

		if (canvasState.m_PressedNode < graphView.m_Nodes.size())
		{
			return graphView.m_Nodes[canvasState.m_PressedNode].m_Position;
		}

		if (canvasState.m_PressedFrame < graphView.m_Frames.size())
		{
			return graphView.m_Frames[canvasState.m_PressedFrame].m_Position;
		}

		return {};
	}

	// While a move drags: marks the pressed node, snaps the shift and finds a link to insert into.
	void UpdateMoveDelta(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ImGuiIO& io = frame.m_Io;
		core::Vec2 delta = frame.m_MouseWorld - canvasState.m_DragStartWorld;

		// A click is judged on the screen: zooming under a still cursor does not turn a press into a drag.
		if (IsPastClickThreshold(canvasState, frame.m_MouseScreen - canvasState.m_DragStart))
		{
			canvasState.m_WasDragged = true;
		}

		if (canvasState.m_WasDragged)
		{
			// A press that did not select its node (Ctrl) adds it once it becomes a drag.
			const u32 pressedNode = canvasState.m_PressedNode;
			const u32 selectionSize = canvasState.m_IsNodeSelected.Size();

			if (pressedNode < selectionSize && !canvasState.m_IsNodeSelected[pressedNode])
			{
				canvasState.m_IsNodeSelected.Set(pressedNode);
				frame.m_Events.m_HasSelectionChanged = true;
			}

			if (io.KeyCtrl)
			{
				// the card under the cursor lands on the grid, and the rest of the selection keeps its place beside it
				const core::Vec2 corner = SnapCorner(frame);
				const core::Vec2 target = corner + delta;
				delta =
				{
					.x = std::round(target.x / SNAP_STEP) * SNAP_STEP - corner.x,
					.y = std::round(target.y / SNAP_STEP) * SNAP_STEP - corner.y,
				};
			}

			const core::Vec2 layoutShift = delta - canvasState.m_DragDelta;
			canvasState.m_DragDelta = delta;
			// Nothing is put into a link by a release outside the canvas, on an overlay, or with Alt held. Alt pressed
			// during the move does nothing else: the keys of the press decide about links and the selection.
			canvasState.m_InsertTarget = frame.m_Hovered && !frame.m_IsOverOverlay && !io.KeyAlt
				? FindMoveInsert(canvasState, frame.m_Graph, layoutShift, frame.m_MouseWorld)
				: ui::LinkInsert{};
		}
	}

	// Releasing a move: reports the moved nodes and frames, or a click on the pressed node.
	void ReleaseMoveDrag(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		ui::CanvasEvents& events = frame.m_Events;

		if (canvasState.m_WasDragged)
		{
			events.m_NodeInsert = canvasState.m_InsertTarget;

			canvasState.m_IsNodeSelected.CollectSetBits(events.m_MovedNodes);
			canvasState.m_IsFrameSelected.CollectSetBits(events.m_MovedFrames);

			events.m_MoveDelta = canvasState.m_DragDelta;
		}
		else if (canvasState.m_PressedNode < canvasState.m_IsNodeSelected.Size())
		{
			ClickNode(canvasState, events);
		}

		canvasState.m_DragType = ui::DragType::NONE;
		canvasState.m_DragDelta = {};
		canvasState.m_InsertTarget = {};
		canvasState.m_PressedNode = ui::INVALID_INDEX;
		canvasState.m_PressedFrame = ui::INVALID_INDEX;
	}

	// Moves the selection while the left button drags, and reports it on release.
	void UpdateMoveDrag(CanvasFrame& frame)
	{
		UpdateMoveDelta(frame);

		if (!frame.m_IsLeftButtonDown)
		{
			ReleaseMoveDrag(frame);
		}
	}

	// Applies the box select to the nodes and frames the box covers.
	void UpdateBoxSelection(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;
		const ui::Rect box = ui::MakeRectFromCorners(canvasState.m_DragStartWorld, frame.m_MouseWorld);
		CORE_ASSERT(canvasState.m_NodeLayouts.size() >= canvasState.m_IsNodeSelected.Size());

		for (u32 i = 0; i < canvasState.m_IsNodeSelected.Size(); ++i)
		{
			const bool isCovered = ui::DoRectsOverlap(box, canvasState.m_NodeLayouts[i].m_Rect);
			canvasState.m_IsNodeSelected.Set
			(
				i,
				IsSelectedByBox(canvasState.m_BoxSelectOp, canvasState.m_BoxBaseNodes.Test(i), isCovered)
			);
		}

		for (u32 f = 0; f < canvasState.m_IsFrameSelected.Size(); ++f)
		{
			const ui::Rect frameRect = ui::MakeRect(graphView.m_Frames[f].m_Position, graphView.m_Frames[f].m_Size);

			const bool isCovered = ui::ContainsRect(box, frameRect);
			canvasState.m_IsFrameSelected.Set
			(
				f,
				IsSelectedByBox(canvasState.m_BoxSelectOp, canvasState.m_BoxBaseFrames.Test(f), isCovered)
			);
		}
	}

	// A click on a link selects it, or removes it with Alt; the same press with a drag was a box select.
	void ApplyBoxSelectLinkClick(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;
		const std::size_t linkCount = graphView.m_Links.size();

		if (canvasState.m_WasDragged || canvasState.m_PressedLink >= linkCount)
		{
			return;
		}

		if (canvasState.m_BoxSelectOp == ui::BoxSelectOp::REPLACE)
		{
			ui::SelectLink(canvasState, graphView, canvasState.m_PressedLink);
		}
		else if (canvasState.m_BoxSelectOp == ui::BoxSelectOp::REMOVE)
		{
			frame.m_Events.m_RemovedLinks.push_back(canvasState.m_PressedLink);
		}
	}

	// A box select: updates the selection while dragging, and on release handles a click on a link.
	void UpdateBoxSelectDrag(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;

		if (IsPastClickThreshold(canvasState, frame.m_MouseScreen - canvasState.m_DragStart))
		{
			canvasState.m_WasDragged = true;
		}

		UpdateBoxSelection(frame);

		if (!frame.m_IsLeftButtonDown)
		{
			ApplyBoxSelectLinkClick(frame);
			frame.m_Events.m_HasSelectionChanged = true;
			canvasState.m_DragType = ui::DragType::NONE;
			canvasState.m_PressedLink = ui::INVALID_INDEX;
		}
	}

	// A link drag: on release it connects, removes or drops the link.
	void UpdateLinkDrag(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

		if (IsPastClickThreshold(canvasState, frame.m_MouseScreen - canvasState.m_DragStart))
		{
			canvasState.m_WasDragged = true;
		}

		if (!frame.m_IsLeftButtonDown)
		{
			const u32 targetSocket = canvasState.m_HoveredSocket;
			// Nothing is hovered outside the canvas, under another window or on an overlay either: a release there
			// leaves the graph as it was.
			const bool isOverEmptyCanvas =
				frame.m_Hovered && !frame.m_IsOverOverlay && canvasState.m_HoveredNode == ui::INVALID_INDEX;

			if (!canvasState.m_WasDragged && canvasState.m_BreakSocket != ui::INVALID_INDEX)
			{
				ReportSocketLinkRemoval(frame.m_Graph, canvasState.m_BreakSocket, frame.m_Events);
			}
			else if (targetSocket != ui::INVALID_INDEX || isOverEmptyCanvas)
			{
				FinishLink(canvasState, frame.m_Graph, targetSocket, frame.m_Events);
			}

			canvasState.m_DragType = ui::DragType::NONE;
			canvasState.m_LinkSourceSocket = ui::INVALID_INDEX;
			canvasState.m_DetachedLink = ui::INVALID_INDEX;
			canvasState.m_BreakSocket = ui::INVALID_INDEX;
		}
	}

	// A drag on the minimap: centres the view on the cursor.
	void UpdateMinimapDrag(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const OverlayRects& overlays = frame.m_Overlays;
		const core::Vec2 mouseScreen = frame.m_MouseScreen;
		const MinimapTransform map = MakeMinimapTransform
		(
			canvasState,
			overlays.m_Minimap,
			ui::VisibleWorldRect(canvasState.m_View, canvasState.m_ScreenSize)
		);

		if (ImGui::IsMousePosValid())
		{
			// A cursor outside the minimap stands for its nearest edge.
			const core::Vec2 cursor =
			{
				.x = std::clamp
				(
				mouseScreen.x,
				overlays.m_Minimap.min.x,
				overlays.m_Minimap.max.x
				),
				.y = std::clamp
				(
				mouseScreen.y,
				overlays.m_Minimap.min.y,
				overlays.m_Minimap.max.y
				),
			};

			canvasState.m_View = ui::CenterViewOn(canvasState.m_View, canvasState.m_ScreenSize, MinimapToWorld(map, cursor));
		}

		if (!frame.m_IsLeftButtonDown)
		{
			canvasState.m_DragType = ui::DragType::NONE;
		}
	}

	// Updates the running drag, and finishes it when its button is released.
	void UpdateDrag(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		// --- drag update and release ------------------------------------------------------------------------------
		frame.m_IsLeftButtonDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);

		// A press that a focus loss cuts off before any drag is no click: it must not remove a link or switch a value.
		const bool isCutOff = !ImGui::IsMousePosValid() && !canvasState.m_WasDragged;

		if (isCutOff && canvasState.m_DragType != ui::DragType::NONE)
		{
			ui::EndValueEdit(canvasState);
			ui::EndDrag(canvasState);
		}

		switch (canvasState.m_DragType)
		{
			case ui::DragType::PAN: UpdatePanDrag(frame); break;
			case ui::DragType::RIGHT_BUTTON: UpdateRightButtonDrag(frame); break;
			case ui::DragType::VALUE: UpdateValueDrag(canvasState, frame.m_Graph, frame.m_MouseScreen, frame.m_Events); break;
			case ui::DragType::MOVE: UpdateMoveDrag(frame); break;
			case ui::DragType::BOX_SELECT: UpdateBoxSelectDrag(frame); break;
			case ui::DragType::LINK: UpdateLinkDrag(frame); break;
			case ui::DragType::MINIMAP: UpdateMinimapDrag(frame); break;
			case ui::DragType::NONE:
			default: break;
		}
	}

	// Keys that fit the view, select, delete, add, bypass or frame the selection.
	void HandleSelectionKeys(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		ui::CanvasEvents& events = frame.m_Events;
		const ImGuiIO& io = frame.m_Io;

		if (ImGui::IsKeyPressed(ImGuiKey_Home, false))
		{
			ui::FitView(canvasState, frame.m_Graph, false);
		}

		if (ImGui::IsKeyPressed(ImGuiKey_Period, false))
		{
			ui::FitView(canvasState, frame.m_Graph, true);
		}

		// The keys below select, delete or edit: during a drag they would move the whole selection with it, or end it.
		if (canvasState.m_DragType != ui::DragType::NONE)
		{
			return;
		}

		const bool isAPressed = ImGui::IsKeyPressed(ImGuiKey_A, false);

		if (!io.KeyAlt && !io.KeyShift && isAPressed) // A or Ctrl+A
		{
			ui::SelectAll(canvasState, frame.m_Graph);
			events.m_HasSelectionChanged = true;
		}
		if (io.KeyAlt && !io.KeyShift && isAPressed)
		{
			ui::ClearSelection(canvasState);
			events.m_HasSelectionChanged = true;
		}

		// With Ctrl or Alt held the keys are other chords (Ctrl+X cuts, Ctrl+Delete reconnects) and delete nothing.
		const bool isDeletePressed = !frame.m_Options.m_IsDeleteKeyTaken && ImGui::IsKeyPressed(ImGuiKey_Delete, false);
		const bool isXPressed = !frame.m_Options.m_IsDeleteKeyTaken && ImGui::IsKeyPressed(ImGuiKey_X, false);
		// A drag that ended in this frame may have moved a link: the move names it by its index, which a removal would shift.
		const bool hasMovedLink = !events.m_MovedLinks.empty();
		const bool isDeleteKey = !io.KeyCtrl && !io.KeyAlt && !hasMovedLink && (isDeletePressed || isXPressed);

		if (isDeleteKey)
		{
			const u32 selectedLink = ui::SelectedLink(canvasState, frame.m_Graph);

			if (selectedLink != ui::INVALID_INDEX)
			{
				events.m_RemovedLinks.push_back(selectedLink);
				canvasState.m_LinkSelection = {};
			}
			else
			{
				events.m_IsDeleteRequested = true;
			}
		}

		if (io.KeyShift && !io.KeyAlt && isAPressed)
		{
			events.m_IsAddNodeRequested = true;
			// the middle of the view while the pointer rests on another panel or on the minimap and the buttons of the
			// canvas: the node would be added out of sight there
			const bool isPointerOnGraph = frame.m_Hovered && !frame.m_IsOverOverlay;
			const ui::Vec2 middle = canvasState.m_ScreenOrigin + canvasState.m_ScreenSize * 0.5f;
			events.m_ClickWorldPosition = isPointerOnGraph
				? frame.m_MouseWorld
				: ui::ScreenToWorld(canvasState.m_View, canvasState.m_ScreenOrigin, middle);
		}

		// Bypass and framing wait for a drag to end, as the clipboard keys do: the change would end it and lose what it did.
		const bool isDragIdle = canvasState.m_DragType == ui::DragType::NONE;
		const bool isMPressed = ImGui::IsKeyPressed(ImGuiKey_M, false);

		if (isDragIdle && !io.KeyCtrl && isMPressed)
		{
			events.m_IsBypassRequested = true;
		}

		const bool isJPressed = ImGui::IsKeyPressed(ImGuiKey_J, false);

		if (isDragIdle && io.KeyCtrl && isJPressed)
		{
			events.m_IsFrameSelectionRequested = true;
		}
	}

	// The clipboard, delete-and-reconnect and duplicate chords.
	void HandleClipboardKeys(CanvasFrame& frame)
	{
		ui::CanvasEvents& events = frame.m_Events;
		const ImGuiIO& io = frame.m_Io;
		// The clipboard keys and "delete and reconnect" wait for a drag to end: the nodes they add or remove would end it
		// and lose what it did.
		const bool isDragIdle = frame.m_State.m_DragType == ui::DragType::NONE;
		// Ctrl+Alt is AltGr on some keyboards, which types a character.
		const bool isControlChord = isDragIdle && io.KeyCtrl && !io.KeyAlt && !io.KeyShift;

		const bool isCPressed = ImGui::IsKeyPressed(ImGuiKey_C, false);
		const bool isXPressed = ImGui::IsKeyPressed(ImGuiKey_X, false);
		const bool isVPressed = ImGui::IsKeyPressed(ImGuiKey_V, false);

		if (isControlChord && isCPressed)
		{
			events.m_IsCopyRequested = true;
		}

		if (isControlChord && isXPressed)
		{
			events.m_IsCutRequested = true;
		}

		if (isControlChord && isVPressed)
		{
			events.m_IsPasteRequested = true;
			events.m_IsPointerOnCanvas = frame.m_Hovered && !frame.m_IsOverOverlay;
			events.m_ClickWorldPosition = frame.m_MouseWorld;
		}

		const bool isDeletePressed = ImGui::IsKeyPressed(ImGuiKey_Delete, false);
		const bool isBackspacePressed = ImGui::IsKeyPressed(ImGuiKey_Backspace, false);
		const bool isReconnectKeyPressed = isDeletePressed || isBackspacePressed;

		if (isControlChord && isReconnectKeyPressed)
		{
			events.m_IsDeleteAndReconnectRequested = true;
		}

		// Shift+D or Ctrl+D
		const bool isDuplicateChord = isDragIdle && !io.KeyAlt && io.KeyCtrl != io.KeyShift;

		const bool isDPressed = ImGui::IsKeyPressed(ImGuiKey_D, false);

		if (isDuplicateChord && isDPressed)
		{
			events.m_IsDuplicateRequested = true;
		}
	}

	// Keyboard shortcuts, while the canvas has focus and no text is being typed.
	void HandleKeys(CanvasFrame& frame)
	{
		// --- keys ---------------------------------------------------------------------------------------------------
		const bool isPopupEdit = IsPopupValueEdit(frame.m_State.m_ValueEdit);

		if (frame.m_IsFocused && !frame.m_Io.WantTextInput && !isPopupEdit)
		{
			HandleSelectionKeys(frame);
			HandleClipboardKeys(frame);
		}
	}

	// Records the type and side of the dragged link so that cards can dim or glow their sockets.
	void BeginDraggedLinkHighlight(const CanvasFrame& frame, Painter& painter)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;

		if (canvasState.m_DragType == ui::DragType::LINK &&
			canvasState.m_LinkSourceSocket != ui::INVALID_INDEX)
		{
			CORE_ASSERT(canvasState.m_LinkSourceSocket < graphView.m_Sockets.size());
			painter.m_DraggedLinkType = ui::SocketTypeIDOf(graphView.m_Sockets[canvasState.m_LinkSourceSocket]);

			const ui::NodeRow& fromNode = graphView.m_Nodes[canvasState.m_SocketOwnerNodes[canvasState.m_LinkSourceSocket]];
			painter.m_IsLinkFromOutput = (canvasState.m_LinkSourceSocket - fromNode.m_FirstSocket) < fromNode.m_OutputCount;
		}
	}

	// Draws the cards and reroutes inside the visible rectangle and counts them.
	void DrawNodeCards(const CanvasFrame& frame, const Painter& painter)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;
		PROFILE_ZONE("ui.cards");
		u32 visibleNodeCount = 0;

		for (u32 i = 0; i < graphView.m_Nodes.size(); ++i)
		{
			const ui::Rect& worldRect = canvasState.m_NodeLayouts[i].m_Rect;
			const ui::Rect drawnWorldRect = ui::ExpandRect(worldRect, CARD_DRAW_REACH);

			if (!ui::DoRectsOverlap(drawnWorldRect, painter.m_VisibleWorldRect))
			{
				continue;
			}

			++visibleNodeCount;
			const bool isReroute = (graphView.m_Nodes[i].m_Flags & ui::NODE_REROUTE) != 0;
			// Text queued for a card below must not show through this one. A card hides text only where its body is: its
			// faint shadow and glow (CARD_DRAW_REACH) over a neighbour's text do not justify a flush, so a canvas of
			// non-overlapping cards queues all card text and draws it once. A reroute is a small disc with a ring: its reach counts.
			const ui::Rect& occluderWorldRect = isReroute ? drawnWorldRect : worldRect;
			painter.BeginTextOccluder(painter.ToScreen(occluderWorldRect.min), painter.ToScreen(occluderWorldRect.max));

			if (painter.IsGPU())
			{
				painter.ExtendGPUBatch(i);
			}

			if (isReroute)
			{
				DrawReroute(painter, i);
			}
			else
			{
				DrawCard(painter, i);
				painter.EndTextOwner(painter.ToScreen(worldRect.min), painter.ToScreen(worldRect.max));
			}
		}

		if (painter.IsGPU())
		{
			painter.CloseGPUBatch();
		}

		painter.FlushText(); // card text under the live link, the selection box and the overlays
		canvasState.m_Stats.m_VisibleNodeCount = visibleNodeCount;
	}

	// The live link that follows the cursor while a link is dragged.
	void DrawLiveLink(const CanvasFrame& frame, const Painter& painter)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;

		if (!(canvasState.m_DragType == ui::DragType::LINK &&
			canvasState.m_LinkSourceSocket != ui::INVALID_INDEX
			)) // the live link
		{
			return;
		}

		CORE_ASSERT(canvasState.m_LinkSourceSocket < canvasState.m_SocketPositions.size());
		const core::Vec2 from = ui::WorldToScreen
		(
			canvasState.m_View,
			canvasState.m_ScreenOrigin,
			canvasState.m_SocketPositions[canvasState.m_LinkSourceSocket]
		);

		core::Vec2 to = frame.m_MouseScreen;

		if (canvasState.m_HoveredSocket != ui::INVALID_INDEX &&
			canvasState.m_HoveredSocket != canvasState.m_LinkSourceSocket)
		{
			to = ui::WorldToScreen
			(
				canvasState.m_View,
				canvasState.m_ScreenOrigin,
				canvasState.m_SocketPositions[canvasState.m_HoveredSocket]
			);
		}

		const core::Vec2 outputEnd = painter.m_IsLinkFromOutput ? from : to;
		const core::Vec2 inputEnd = painter.m_IsLinkFromOutput ? to : from;
		const ui::Bezier curve = MakeScreenLinkCurve(painter, outputEnd, inputEnd);
		const u32 color = ui::SocketColor(graphView.m_Sockets[canvasState.m_LinkSourceSocket].m_Type);

		StrokeBezier(painter, curve, ui::WithAlpha(ui::PACKED_BLACK, 90), LINK_WIDTH * painter.m_Zoom + 3.0f);

		StrokeBezier(painter, curve, color, std::max(LINK_WIDTH * painter.m_Zoom, 1.5f) + 0.5f);
	}

	// The rubber-band rectangle of a box select.
	void DrawSelectionBox(const CanvasFrame& frame, const Painter& painter)
	{
		const ui::CanvasState& canvasState = frame.m_State;

		if (canvasState.m_DragType != ui::DragType::BOX_SELECT)
		{
			return;
		}

		const core::Vec2 start =
			ui::WorldToScreen(canvasState.m_View, canvasState.m_ScreenOrigin, canvasState.m_DragStartWorld);

		const ui::Rect box = ui::MakeRectFromCorners(start, frame.m_MouseScreen);
		painter.m_DrawList->AddRectFilled
		(
			ToImVec2(box.min),
			ToImVec2(box.max),
			ui::WithAlpha(ui::ThemeColor(ui::ColorRole::ACCENT), 36),
			2.0f
		);

		painter.m_DrawList->AddRect
		(
			ToImVec2(box.min),
			ToImVec2(box.max),
			ui::WithAlpha(ui::ThemeColor(ui::ColorRole::ACCENT), 200),
			2.0f,
			0,
			1.0f
		);
	}

	// The hint text centred on an empty canvas.
	void DrawEmptyHint(const CanvasFrame& frame, const Painter& painter)
	{
		const ui::CanvasOptions& options = frame.m_Options;

		const bool areNodesEmpty = frame.m_Graph.m_Nodes.empty();
		const bool areFramesEmpty = frame.m_Graph.m_Frames.empty();

		if (areNodesEmpty && areFramesEmpty && options.m_EmptyHint)
		{
			const f32 fontSize = painter.Px(EMPTY_HINT_FONT_SIZE);
			const ImVec2 ts = painter.m_Fonts->m_Regular->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, options.m_EmptyHint);

			painter.m_DrawList->AddText
			(
				painter.m_Fonts->m_Regular,
				fontSize,
				ImVec2(frame.m_Origin.x + (frame.m_Size.x - ts.x) * 0.5f, frame.m_Origin.y + (frame.m_Size.y - ts.y) * 0.5f),
				ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
				options.m_EmptyHint
			);
		}
	}

	// The status pill and the zoom and fit buttons.
	void DrawOverlayButtons(const CanvasFrame& frame, const Painter& painter)
	{
		const OverlayRects& overlays = frame.m_Overlays;
		DrawStatusPill(painter, frame.m_State, overlays.m_FitButton.min.x);
		DrawOverlayButton(painter, overlays.m_ZoomInButton, OverlayButtonType::ZOOM_IN, frame.m_IsOverZoomIn);

		DrawOverlayButton(painter, overlays.m_ZoomOutButton, OverlayButtonType::ZOOM_OUT, frame.m_IsOverZoomOut);

		DrawOverlayButton(painter, overlays.m_FitButton, OverlayButtonType::FIT, frame.m_IsOverFitButton);

		ui::WidgetTable* widgets = frame.m_State.m_Widgets;
		ui::RecordWidgetRect(widgets, overlays.m_ZoomInButton, true, "CanvasDraw/Overlay/Zoom in");
		ui::RecordWidgetRect(widgets, overlays.m_ZoomOutButton, true, "CanvasDraw/Overlay/Zoom out");
		ui::RecordWidgetRect(widgets, overlays.m_FitButton, true, "CanvasDraw/Overlay/Fit");
	}

	// Draws the canvas inside its clip rectangle: grid, frames, links, cards, live link, overlays.
	void DrawCanvasLayers(const CanvasFrame& frame, Painter& painter)
	{
		ImDrawList* drawList = painter.m_DrawList;
		const ImVec2 origin = frame.m_Origin;
		const ImVec2 canvasSize = frame.m_Size;
		// --- draw -------------------------------------------------------------------------------------------------
		drawList->PushClipRect(origin, ImVec2(origin.x + canvasSize.x, origin.y + canvasSize.y), true);

		drawList->AddRectFilled
		(
			origin,
			ImVec2(origin.x + canvasSize.x, origin.y + canvasSize.y),
			ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND)
		);

		ui::RectOverlapGrid gpuOwners;
		// once for both paths: the GPU build input and the cards below read it
		BeginDraggedLinkHighlight(frame, painter);

		if (painter.IsGPU())
		{
			ui::CanvasGPUBuildInput input;
			input.m_Origin = frame.m_State.m_ScreenOrigin;
			input.m_ScreenSize = frame.m_State.m_ScreenSize;
			input.m_IsLowZoom = painter.m_IsLowZoomLod;
			input.m_ShowsGrid = frame.m_Options.m_ShowGrid;
			input.m_DraggedLinkType = painter.m_DraggedLinkType;
			ui::BuildCanvasGPUScene(frame.m_State, frame.m_Graph, input);
			ui::InitializeRectOverlapGrid
			(
				gpuOwners,
				ui::Rect
				{
					.min = FromImVec2(origin),
					.max = core::Vec2{ .x = origin.x + canvasSize.x, .y = origin.y + canvasSize.y },
				}
			);

			painter.m_GpuOwners = &gpuOwners;
		}

		if (frame.m_Options.m_ShowGrid)
		{
			DrawGrid(painter);
		}

		// Batched MSDF text: the queue lives in the canvas state (its memory is kept), the overlap grid on the stack.
		ui::RectOverlapGrid queuedTextOwners;
		const ui::Fonts& fonts = *painter.m_Fonts;

		if (fonts.m_MSDFRegular != nullptr || fonts.m_MSDFBold != nullptr || fonts.m_MSDFMonospace != nullptr)
		{
			ui::InitializeRectOverlapGrid
			(
				queuedTextOwners,
				ui::Rect
				{
					.min = FromImVec2(origin),
					.max = core::Vec2{ .x = origin.x + canvasSize.x, .y = origin.y + canvasSize.y },
				}
			);

			painter.m_TextBatch = &frame.m_State.m_TextBatch;
			painter.m_QueuedTextOwners = &queuedTextOwners;
			painter.m_PendingStrikes = &frame.m_State.m_StrikeLines;
			frame.m_State.m_StrikeLines.clear();
		}

		DrawFrames(painter);
		DrawLinks(painter, frame.m_State);
		DrawNodeCards(frame, painter);
		DrawLiveLink(frame, painter);
		DrawSelectionBox(frame, painter);
		DrawEmptyHint(frame, painter);

		if (frame.m_Options.m_ShowOverlays)
		{
			DrawOverlayButtons(frame, painter);
		}

		if (frame.m_Options.m_ShowMinimap)
		{
			DrawMinimap(painter, frame.m_State, frame.m_Overlays, frame.m_State.m_ScreenSize);
			ui::RecordWidgetRect(frame.m_State.m_Widgets, frame.m_Overlays.m_Minimap, true, "CanvasDraw/Overlay/Minimap");
		}

		painter.FlushText(); // anything queued by the overlays
		painter.m_TextBatch = nullptr;
		painter.m_QueuedTextOwners = nullptr;
		painter.m_PendingStrikes = nullptr;
		drawList->PopClipRect();
	}

	// What a socket's shape stands for in a material graph.
	const char* ValueShapeName(ui::SocketShape shape)
	{
		switch (shape)
		{
			case ui::SocketShape::CIRCLE: return "uniform value";
			case ui::SocketShape::SQUARE: return "resource handle";
			default: return "varying per pixel";
		}
	}

	// What it stands for in a frame graph (CanvasOptions::m_AreSocketsResources).
	const char* ResourceShapeName(ui::SocketShape shape)
	{
		switch (shape)
		{
			case ui::SocketShape::CIRCLE: return "buffer";
			case ui::SocketShape::SQUARE: return "color texture";
			default: return "depth texture";
		}
	}

	// The tooltip of a hovered socket in a frame graph: the texture or buffer behind it.
	void ShowResourceTooltip(const ui::SocketRow& socket)
	{
		ImGui::BeginTooltip();
		ImGui::PushStyleColor(ImGuiCol_Text, ui::SocketColor(socket.m_Type));
		ImGui::TextUnformatted(socket.m_Name);
		ImGui::PopStyleColor();
		ImGui::TextDisabled("%s", ResourceShapeName(socket.m_Shape));
		ImGui::EndTooltip();
	}

	// The tooltip of a hovered socket: its type, name, shape (uniform, resource or varying) and how to unlink it.
	void ShowSocketTooltip(const ui::CanvasState& canvasState, const ui::GraphView& graphView, bool isReadOnly)
	{
		CORE_ASSERT(canvasState.m_HoveredSocket < graphView.m_Sockets.size());
		const ui::SocketRow& socket = graphView.m_Sockets[canvasState.m_HoveredSocket];
		ImGui::BeginTooltip();
		ImGui::PushStyleColor(ImGuiCol_Text, ui::SocketColor(socket.m_Type));
		ImGui::TextUnformatted(ui::SocketTypeName(socket.m_Type));
		ImGui::PopStyleColor();
		ImGui::SameLine();
		ImGui::TextDisabled("%s", socket.m_Name);
		ImGui::TextDisabled("%s", ValueShapeName(socket.m_Shape));

		if (!isReadOnly && canvasState.m_IsSocketLinked[canvasState.m_HoveredSocket])
		{
			ImGui::TextDisabled("Alt click removes its links.");
		}

		ImGui::EndTooltip();
	}

	// The tooltip of a hovered link: its socket types (its resource in a frame graph), the node titles and how to remove it.
	void ShowLinkTooltip(const ui::CanvasState& canvasState, const ui::GraphView& graphView, const ui::CanvasOptions& options)
	{
		CORE_ASSERT(canvasState.m_HoveredLink < graphView.m_Links.size());
		const ui::LinkRow& link = graphView.m_Links[canvasState.m_HoveredLink];
		const ui::SocketRow& from = graphView.m_Sockets[link.m_FromSocket];
		const ui::SocketRow& to = graphView.m_Sockets[link.m_ToSocket];
		ImGui::BeginTooltip();

		if (options.m_AreSocketsResources)
		{
			ImGui::Text("%s (%s)", from.m_Name, ResourceShapeName(from.m_Shape));
		}
		else
		{
			ImGui::Text("%s -> %s", ui::SocketTypeName(from.m_Type), ui::SocketTypeName(to.m_Type));
		}

		ImGui::TextDisabled
		(
			"%s -> %s",
			graphView.m_Nodes[canvasState.m_SocketOwnerNodes[link.m_FromSocket]].m_Title,
			graphView.m_Nodes[canvasState.m_SocketOwnerNodes[link.m_ToSocket]].m_Title
		);

		if (!options.m_IsReadOnly)
		{
			ImGui::TextDisabled("Click selects it; Delete or X then removes it. Alt click removes it at once.");
		}

		ImGui::EndTooltip();
	}

	// The tooltip of whatever the idle cursor is over, in priority order.
	void ShowCanvasTooltip(const CanvasFrame& frame, const Painter& painter)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;

		if (painter.m_ClippedTextTooltip != nullptr && !frame.m_IsOverOverlay)
		{
			ImGui::SetTooltip("%s", painter.m_ClippedTextTooltip);
		}
		else if (frame.m_Options.m_AreSocketsResources && canvasState.m_HoveredSocket != ui::INVALID_INDEX)
		{
			ShowResourceTooltip(graphView.m_Sockets[canvasState.m_HoveredSocket]);
		}
		else if (canvasState.m_HoveredSocket != ui::INVALID_INDEX)
		{
			ShowSocketTooltip(canvasState, graphView, frame.m_Options.m_IsReadOnly);
		}
		else if (canvasState.m_HoveredValueSocket != ui::INVALID_INDEX)
		{
			const ui::SocketType type = graphView.m_Sockets[canvasState.m_HoveredValueSocket].m_Type;
			ImGui::SetTooltip("%s", ValueFieldTooltip(type));
		}
		else if (canvasState.m_HoveredLink != ui::INVALID_INDEX)
		{
			ShowLinkTooltip(canvasState, graphView, frame.m_Options);
		}
		else if (frame.m_IsOverZoomIn || frame.m_IsOverZoomOut)
		{
			// The step count and the range come from the constants the zoom uses, so the text cannot drift from them.
			char text[MAX_TOOLTIP_BYTES];
			std::snprintf
			(
				text,
				sizeof(text),
				"Zoom %s the centre by %d wheel steps (zoom range %d to %d percent).",
				frame.m_IsOverZoomIn ? "in on" : "out from",
				static_cast<int>(ZOOM_BUTTON_STEPS),
				static_cast<int>(ui::MIN_ZOOM * PERCENT_PER_ZOOM + 0.5f),
				static_cast<int>(ui::MAX_ZOOM * PERCENT_PER_ZOOM + 0.5f)
			);

			ImGui::SetTooltip("%s", text);
		}
		else if (frame.m_IsOverFitButton)
		{
			ImGui::SetTooltip("Fit all: show every node and frame, at 100 percent zoom at most (Home).");
		}
		else if (frame.m_IsOverMinimap)
		{
			ImGui::SetTooltip("Map of the graph; the box is the visible part. Click or drag to move the view there.");
		}
	}

	// Tooltips (drawn through ImGui windows, so after the clip rectangle is popped) and the edit cursor.
	void ShowCanvasHints(const CanvasFrame& frame, const Painter& painter)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		const bool isIdleOverCanvas = frame.m_Hovered && canvasState.m_DragType == ui::DragType::NONE;

		// The cursor over a value field says it can be edited, with or without tooltips.
		if (isIdleOverCanvas && canvasState.m_HoveredSocket == ui::INVALID_INDEX &&
			canvasState.m_HoveredValueSocket != ui::INVALID_INDEX)
		{
			const ui::SocketType type = frame.m_Graph.m_Sockets[canvasState.m_HoveredValueSocket].m_Type;

			if (ui::IsValueFieldEditable(type))
			{
				ImGui::SetMouseCursor(IsNumberType(type) ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_Hand);
			}
		}

		const bool areTooltipsShown = ui::AreTooltipsShown();

		if (isIdleOverCanvas && areTooltipsShown)
		{
			ShowCanvasTooltip(frame, painter);
		}
	}
} // namespace

namespace ui
{
	u32 HitTestLink(CanvasState& state, const GraphView& graph, const CanvasOptions& options, core::Vec2 mouseScreen)
	{
		// only what the link test reads: the zoom and origin of the view, the mouse and the level of detail
		Painter painter;
		painter.m_State = &state;
		painter.m_Graph = &graph;
		painter.m_Origin = state.m_ScreenOrigin;
		painter.m_Zoom = PixelsPerWorldUnit(state.m_View);
		painter.m_IsLowZoomLod = options.m_IsLowZoomLodEnabled && painter.m_Zoom < CANVAS_LOD_LOW_ZOOM;
		painter.m_MousePosition = ToImVec2(mouseScreen);

		return FindHoveredLink(painter, state, ScreenToWorld(state.m_View, state.m_ScreenOrigin, mouseScreen));
	}

	void RequestDragCancel(CanvasState& state)
	{
		state.m_DragCancelFrame = ImGui::GetFrameCount();
	}

	void EndHiddenCanvasEdit(CanvasState& canvasState, const GraphView& graphView, CanvasEvents& events)
	{
		ClearCanvasEvents(events);
		CancelStaleDrag(canvasState, graphView);

		const ValueFieldEdit& edit = canvasState.m_ValueEdit;
		const bool isPopupEdit = IsPopupValueEdit(edit);
		const bool hasValueField = HasValueField(canvasState, graphView, edit.m_Socket);

		if (isPopupEdit && hasValueField)
		{
			EndPopupEditClosedFromOutside(canvasState, graphView, events);
		}

		EndValueEdit(canvasState);
		EndDrag(canvasState);
	}

	void DrawCanvas(CanvasState& canvasState, const GraphView& graphView, const CanvasOptions& options, CanvasEvents& events)
	{
		PROFILE_ZONE("ui.canvas");
		const u64 startMicroseconds = profile::CurrentTimeMicroseconds();
		ClearCanvasEvents(events);
		// The UI scale of this frame (UI/Theme.h): every screen size, the text and the hit tests follow it.
		canvasState.m_View.m_PixelScale = options.m_Context ? UIScale(*options.m_Context) : UIScale();

		CanvasFrame frame(canvasState, graphView, options, events, ImGui::GetIO());
		ImDrawList* drawList = ImGui::GetWindowDrawList();

		BeginCanvasItem(frame);
		PrepareCanvasLayout(frame);
		ComputeOverlayHits(frame);
		ApplyWheelNavigation(frame);
		ComputePointerWorld(frame);

		Painter painter;
		InitializePainter(painter, frame, drawList);
		UpdateHover(frame, painter);
		UpdateDragCancel(frame);
		HandleMousePress(frame);
		HandlePressUnderPopup(frame);
		UpdateDrag(frame);
		HandleKeys(frame);

		// a drag, a button or a key may have moved it
		canvasState.m_View = ClampViewPan(canvasState.m_View);
		SetPainterView(painter, frame);

		const int firstDrawCommand = drawList->CmdBuffer.Size;
		DrawCanvasLayers(frame, painter);
		canvasState.m_Stats.m_DrawCommandCount = static_cast<u32>(std::max(drawList->CmdBuffer.Size - firstDrawCommand, 0));

		ShowCanvasHints(frame, painter);
		DrawValuePopup(canvasState, graphView, events);
		canvasState.m_Stats.m_CpuMilliseconds =
			static_cast<f32>(profile::CurrentTimeMicroseconds() - startMicroseconds) * 0.001f;
	}
} // namespace ui
