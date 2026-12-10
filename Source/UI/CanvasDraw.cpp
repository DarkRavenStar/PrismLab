// Source/UI/CanvasDraw.cpp
// DrawCanvas: input handling and ImDrawList drawing of the node canvas (grid, frames, links, cards, overlays).
// Draw order: grid, frames, links, cards, live link, overlays.
#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "imgui.h"

#include "Profile/Profile.h"
#include "UI/Canvas.h"
#include "UI/MsdfCanvasText.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/ValueDrag.h"

namespace
{
	using namespace ui;

	// screen pixels of one wheel notch of a two-finger scroll
	constexpr f32 TOUCHPAD_PAN_PIXELS_PER_NOTCH = 40.0f;
	constexpr f32 PI = 3.14159265f;
	constexpr f32 GRID_MIN_SCREEN_SPACING = 14.0f;
	constexpr u32 GRID_MAJOR_INTERVAL = 4;
	// More than a screen holds at GRID_MIN_SCREEN_SPACING; it ends the grid loops for any view.
	constexpr u32 MAX_GRID_DOTS_PER_AXIS = 1024;
	constexpr f32 CLICK_THRESHOLD_PIXELS = 4.0f;
	constexpr f32 LINK_WIDTH = 2.2f;
	constexpr f32 LINK_HOVER_DISTANCE = 7.0f;
	constexpr u32 LINK_HOVER_SEGMENTS = 20;
	constexpr u32 LINK_ALPHA = 205;
	// pixels an outline adds to the width of a marked link
	constexpr f32 SELECTED_LINK_OUTLINE_WIDTH = 5.0f;
	constexpr f32 MINIMAP_WIDTH = 210.0f;
	constexpr f32 MINIMAP_HEIGHT = 140.0f;
	constexpr f32 MINIMAP_WORLD_PADDING = 30.0f; // world units around what the minimap shows
	constexpr f32 OVERLAY_MARGIN = 12.0f;
	constexpr f32 ZOOM_BUTTON_SIZE = 28.0f;
	constexpr u32 MINIMAP_NODE_BUDGET = 1500;
	constexpr f32 TITLE_FONT_SIZE = 15.0f;
	constexpr f32 LABEL_FONT_SIZE = 14.0f;
	constexpr f32 FRAME_TITLE_FONT_SIZE = 16.0f;
	constexpr f32 VALUE_FONT_SIZE = 12.5f;
	constexpr f32 BADGE_FONT_SIZE = 10.0f;
	constexpr f32 SNAP_STEP = GRID_SPACING * 0.5f;
	constexpr const char* VALUE_POPUP_NAME = "##canvas_value";
	constexpr f32 VALUE_INPUT_WIDTH = 110.0f; // pixels
	constexpr f32 VALUE_PICKER_WIDTH = 220.0f; // pixels

	ImVec2 ToImVec2(Vec2 vector)
	{
		return ImVec2(vector.x, vector.y);
	}
	Vec2 FromImVec2(ImVec2 v)
	{
		return Vec2{ .x = v.x, .y = v.y };
	}

	// Pixel font size for a world size at the current zoom, rounded to half pixels so glyph bakes stay bounded.
	f32 FontPixelSize(f32 worldSize, f32 zoom)
	{
		return std::max(std::round(worldSize * zoom * 2.0f) * 0.5f, 1.0f);
	}

	struct Painter
	{
		ImDrawList* m_DrawList = nullptr;
		CanvasState* m_State = nullptr;
		const GraphView* m_Graph = nullptr;
		const Fonts* m_Fonts = nullptr;
		Vec2 m_Origin;
		f32 m_Zoom = 1.0f;
		Rect m_VisibleWorldRect; // world rectangle on screen
		f32 m_TimeSeconds = 0.0f;
		ImVec2 m_MousePosition;
		mutable const char* m_ClippedTextTooltip = nullptr;
		// type of the dragged link, NONE when no link is being dragged
		u32 m_DraggedLinkType = INVALID_INDEX;
		bool m_IsLinkFromOutput = true;

		ImVec2 ToScreen(Vec2 world) const
		{
			return ToImVec2(WorldToScreen(m_State->m_View, m_Origin, world));
		}
		f32 ToScreenLength(f32 world) const
		{
			return world * m_Zoom;
		}

		// The MSDF backend that draws `font` (null: use ImGui's bitmap glyphs). Its glyphs are exact at any size, so no size rounding.
		const MsdfTextBackend* MsdfFor(ImFont* font) const
		{
			const MsdfTextBackend* backend = nullptr;
			if (font == m_Fonts->m_Regular)
			{
				backend = m_Fonts->m_MsdfRegular;
			}
			else if (font == m_Fonts->m_Bold)
			{
				backend = m_Fonts->m_MsdfBold;
			}
			else if (font == m_Fonts->m_Monospace)
			{
				backend = m_Fonts->m_MsdfMonospace;
			}

			return backend != nullptr && backend->m_BeginCallback != nullptr &&
					backend->m_EndCallback != nullptr
				? backend
				: nullptr;
		}

		void DrawText(
			ImFont* font,
			f32 worldSize,
			ImVec2 position,
			u32 color,
			const char* text,
			const ImVec4* clip = nullptr
		) const
		{
			if (const MsdfTextBackend* msdf = MsdfFor(font))
			{
				AddMsdfText
				(
					m_DrawList,
					*msdf,
					std::max(worldSize * m_Zoom, 1.0f),
					position,
					color,
					text,
					clip
				);

				return;
			}

			m_DrawList->AddText
			(
				font,
				FontPixelSize(worldSize, m_Zoom),
				position,
				color,
				text,
				nullptr,
				0.0f,
				clip
			);
		}

		f32 TextWidth(ImFont* font, f32 worldSize, const char* text) const
		{
			if (const MsdfTextBackend* msdf = MsdfFor(font))
			{
				return MsdfTextWidth(*msdf, std::max(worldSize * m_Zoom, 1.0f), text);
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

			if (isHovered && m_MousePosition.x >= position.x && m_MousePosition.x < clip.z &&
				m_MousePosition.y >= std::max(position.y, clip.y) &&
				m_MousePosition.y < std::min(position.y + FontPixelSize(worldSize, m_Zoom), clip.w))
			{
				m_ClippedTextTooltip = text;
			}

			std::string shortened(text);
			const char* ellipsis = "...";
			while (!shortened.empty())
			{
				size_t characterStart = shortened.size() - 1;
				while (characterStart > 0 &&
					   (static_cast<unsigned char>(shortened[characterStart]) & 0xc0) == 0x80)
				{
					--characterStart;
				}

				shortened.resize(characterStart);
				const std::string candidate = shortened + ellipsis;
				if (TextWidth(font, worldSize, candidate.c_str()) <= availableWidth)
				{
					DrawText(font, worldSize, position, color, candidate.c_str(), &clip);

					return;
				}
			}

			DrawText(font, worldSize, position, color, ellipsis, &clip);
		}
	};

	// Splits a cubic at t = 0.5 (de Casteljau) for the two-colour link gradient.
	void SplitBezier(const Bezier& curve, Bezier& left, Bezier& right)
	{
		const auto midpoint = [](Vec2 a, Vec2 b)
		{
			return (a + b) * 0.5f;
		};

		const Vec2 p01 = midpoint(curve.p0, curve.p1);
		const Vec2 p12 = midpoint(curve.p1, curve.p2);
		const Vec2 p23 = midpoint(curve.p2, curve.p3);
		const Vec2 p012 = midpoint(p01, p12);
		const Vec2 p123 = midpoint(p12, p23);
		const Vec2 center = midpoint(p012, p123);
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

	void StrokeBezier(const Painter& painter, const Bezier& c, u32 color, f32 width)
	{
		painter.m_DrawList->AddBezierCubic
		(
			ToImVec2(c.p0),
			ToImVec2(c.p1),
			ToImVec2(c.p2),
			ToImVec2(c.p3),
			color,
			width
		);
	}

	// How many of the positions start, start + spacing, ... lie up to `end`, at most MAX_GRID_DOTS_PER_AXIS.
	u32 GridDotCount(f32 start, f32 end, f32 spacing)
	{
		const f32 count = std::floor((end - start) / spacing) + 1.0f;

		return static_cast<u32>(std::clamp(count, 0.0f, static_cast<f32>(MAX_GRID_DOTS_PER_AXIS)));
	}

	void DrawGrid(const Painter& painter)
	{
		PROFILE_ZONE("ui.grid");
		f32 spacing = GRID_SPACING;
		u32 majorEvery = GRID_MAJOR_INTERVAL;
		while (spacing * painter.m_Zoom < GRID_MIN_SCREEN_SPACING)
		{
			spacing *= 2.0f;
			majorEvery = std::max(majorEvery / 2, 1u);
		}

		const Rect& visible = painter.m_VisibleWorldRect;
		if (!std::isfinite(spacing) || !std::isfinite(visible.min.x) ||
			!std::isfinite(visible.min.y) || !std::isfinite(visible.max.x) ||
			!std::isfinite(visible.max.y))
		{
			return;
		}

		const f32 startX = std::floor(visible.min.x / spacing) * spacing;
		const f32 startY = std::floor(visible.min.y / spacing) * spacing;
		// Counted loops: far from the origin a step can be too small to change an f32 position.
		const u32 columnCount = GridDotCount(startX, visible.max.x, spacing);
		const u32 rowCount = GridDotCount(startY, visible.max.y, spacing);
		const u32 dotColor = ThemeColor(ColorRole::CANVAS_DOT);
		const u32 majorDotColor = ThemeColor(ColorRole::CANVAS_DOT_MAJOR);
		const f32 minorDotHalfSize = 0.9f;
		const f32 majorDotHalfSize = 1.3f;
		for (u32 row = 0; row < rowCount; ++row)
		{
			const f32 y = startY + static_cast<f32>(row) * spacing;
			const i32 gridY = static_cast<i32>(std::lround(y / spacing));
			for (u32 column = 0; column < columnCount; ++column)
			{
				const f32 x = startX + static_cast<f32>(column) * spacing;
				const i32 gridX = static_cast<i32>(std::lround(x / spacing));
				const bool isMajor = gridX % static_cast<i32>(majorEvery) == 0 &&
					gridY % static_cast<i32>(majorEvery) == 0;
				ImVec2 screen = painter.ToScreen({ .x = x, .y = y });
				screen.x = std::floor(screen.x) + 0.5f;
				screen.y = std::floor(screen.y) + 0.5f;
				const f32 halfSize = isMajor ? majorDotHalfSize : minorDotHalfSize;
				painter.m_DrawList->AddRectFilled
				(
					ImVec2(screen.x - halfSize, screen.y - halfSize),
					ImVec2(screen.x + halfSize, screen.y + halfSize),
					isMajor ? majorDotColor : dotColor
				);
			}
		}
	}

	void DrawFrames(const Painter& painter)
	{
		PROFILE_ZONE("ui.frames");
		const CanvasState& canvasState = *painter.m_State;
		const GraphView& graphView = *painter.m_Graph;
		for (u32 frameIndex = 0; frameIndex < graphView.m_Frames.size(); ++frameIndex)
		{
			const FrameRow& frame = graphView.m_Frames[frameIndex];
			Rect worldRect = MakeRect(frame.m_Position, frame.m_Size);
			if (canvasState.m_DragType == DragType::MOVE &&
				canvasState.m_IsFrameSelected[frameIndex])
			{
				worldRect.min = worldRect.min + canvasState.m_DragDelta;
				worldRect.max = worldRect.max + canvasState.m_DragDelta;
			}

			if (!DoRectsOverlap(worldRect, painter.m_VisibleWorldRect))
			{
				continue;
			}

			const ImVec2 topLeft = painter.ToScreen(worldRect.min);
			const ImVec2 bottomRight = painter.ToScreen(worldRect.max);
			const u32 frameColor = FrameColor(frame.m_NestingDepth);
			const f32 rounding = painter.ToScreenLength(10.0f);
			const bool isSelected = canvasState.m_IsFrameSelected[frameIndex] != 0;
			painter.m_DrawList
				->AddRectFilled(topLeft, bottomRight, WithAlpha(frameColor, 30), rounding);

			const f32 headerHeight = painter.ToScreenLength(FRAME_HEADER_HEIGHT);
			painter.m_DrawList->AddRectFilled
			(
				topLeft,
				ImVec2(bottomRight.x, topLeft.y + headerHeight),
				WithAlpha(frameColor, 70),
				rounding,
				ImDrawFlags_RoundCornersTop
			);

			painter.m_DrawList->AddRect
			(
				topLeft,
				bottomRight,
				isSelected ? ThemeColor(ColorRole::SELECTION) : WithAlpha(frameColor, 150),
				rounding,
				0,
				isSelected ? 2.0f : 1.0f
			);

			const ImVec4 clip
			(
				topLeft.x,
				topLeft.y,
				bottomRight.x - painter.ToScreenLength(8.0f),
				topLeft.y + headerHeight
			);

			painter.DrawClippedText
			(
				painter.m_Fonts->m_Bold,
				FRAME_TITLE_FONT_SIZE,
				ImVec2
				(
					topLeft.x + painter.ToScreenLength(12.0f),
					topLeft.y + headerHeight * 0.5f -
						FontPixelSize(FRAME_TITLE_FONT_SIZE, painter.m_Zoom) * 0.5f
				),
				MixColors(ThemeColor(ColorRole::TEXT), frameColor, 0.25f),
				frame.m_Title,
				clip,
				canvasState.m_HoveredFrame == frameIndex
			);
		}
	}

	void DrawSocketShape(
		const Painter& painter,
		ImVec2 center,
		f32 radius,
		const SocketRow& socket,
		bool isHovered,
		bool isDimmed
	)
	{
		u32 fillColor = SocketColor(socket.m_Type);
		if (isDimmed)
		{
			fillColor = WithAlpha(fillColor, 70);
		}

		const f32 scaledRadius = isHovered ? radius * 1.35f : radius;
		const u32 ringColor =
			WithAlpha(ThemeColor(ColorRole::CANVAS_BACKGROUND), isDimmed ? 90 : 255);

		switch (socket.m_Shape)
		{
		case SocketShape::DIAMOND:
		case SocketShape::DIAMOND_DOT:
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

			if (socket.m_Shape == SocketShape::DIAMOND_DOT)
			{
				painter.m_DrawList->AddCircleFilled(center, scaledRadius * 0.38f, ringColor, 8);
			}

			break;
		}
		case SocketShape::SQUARE:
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
		case SocketShape::CIRCLE:
		default:
			painter.m_DrawList->AddCircleFilled
			(
				center,
				scaledRadius + painter.ToScreenLength(1.5f),
				ringColor,
				16
			);

			painter.m_DrawList->AddCircleFilled(center, scaledRadius, fillColor, 16);
			break;
		}
	}

	// One inline value field of an unlinked input (`component` picks the field of a vector); highlighted while hovered or
	// edited.
	void DrawValueField(
		const Painter& painter,
		ImVec2 topLeft,
		ImVec2 bottomRight,
		const SocketRow& socket,
		u32 component,
		bool isHighlighted
	)
	{
		const f32 rounding = painter.ToScreenLength(5.0f);
		painter.m_DrawList
			->AddRectFilled(topLeft, bottomRight, ThemeColor(ColorRole::NODE_FIELD), rounding);

		char text[32];
		switch (socket.m_Type)
		{
		case SocketType::COLOR:
		{
			const ImVec2 innerTopLeft
			(
				topLeft.x + painter.ToScreenLength(2.0f),
				topLeft.y + painter.ToScreenLength(2.0f)
			);

			const ImVec2 innerBottomRight
			(
				bottomRight.x - painter.ToScreenLength(2.0f),
				bottomRight.y - painter.ToScreenLength(2.0f)
			);

			painter.m_DrawList->AddRectFilled
			(
				innerTopLeft,
				innerBottomRight,
				PackColor(socket.m_Color),
				painter.ToScreenLength(4.0f)
			);

			painter.m_DrawList->AddRectFilled
			(
				ImVec2
				(
					innerTopLeft.x,
					innerTopLeft.y + (innerBottomRight.y - innerTopLeft.y) * 0.55f
				),
				innerBottomRight,
				WithAlpha(PACKED_BLACK, 36),
				painter.ToScreenLength(4.0f),
				ImDrawFlags_RoundCornersBottom
			);

			break;
		}
		case SocketType::BOOL:
		{
			const f32 centerY = (topLeft.y + bottomRight.y) * 0.5f;
			const f32 boxSize = (bottomRight.y - topLeft.y) * 0.62f;
			const ImVec2 boxTopLeft
			(
				topLeft.x + painter.ToScreenLength(8.0f),
				centerY - boxSize * 0.5f
			);

			const ImVec2 boxBottomRight(boxTopLeft.x + boxSize, centerY + boxSize * 0.5f);
			const bool isOn = socket.m_Value > 0.5f;
			painter.m_DrawList->AddRectFilled
			(
				boxTopLeft,
				boxBottomRight,
				isOn ? ThemeColor(ColorRole::ACCENT) : ThemeColor(ColorRole::WIDGET_BACKGROUND),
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
					ThemeColor(ColorRole::SELECTION),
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
				ThemeColor(ColorRole::TEXT_DIMMED),
				isOn ? "On" : "Off"
			);

			break;
		}
		case SocketType::VECTOR:
		{
			if (component >= ComponentCountOf(socket))
			{
				break;
			}

			// The component's name at the left, its value at the right.
			const f32 textTop = (topLeft.y + bottomRight.y) * 0.5f -
				FontPixelSize(VALUE_FONT_SIZE, painter.m_Zoom) * 0.5f;
			painter.DrawText
			(
				painter.m_Fonts->m_Regular,
				VALUE_FONT_SIZE,
				ImVec2(topLeft.x + painter.ToScreenLength(8.0f), textTop),
				ThemeColor(ColorRole::TEXT_DIMMED),
				VECTOR_COMPONENT_NAMES[component]
			);

			std::snprintf
			(
				text,
				sizeof(text),
				"%.3f",
				static_cast<double>(SocketComponent(socket, component))
			);

			const f32 textWidth =
				painter.TextWidth(painter.m_Fonts->m_Monospace, VALUE_FONT_SIZE, text);

			painter.DrawText
			(
				painter.m_Fonts->m_Monospace,
				VALUE_FONT_SIZE,
				ImVec2(bottomRight.x - painter.ToScreenLength(8.0f) - textWidth, textTop),
				ThemeColor(ColorRole::TEXT),
				text
			);

			break;
		}
		case SocketType::STRING:
		case SocketType::SHADER:
		case SocketType::TEXTURE:
		case SocketType::UNKNOWN: break;
		default:
		{
			const f32 fillFraction = std::clamp(socket.m_Value, 0.0f, 1.0f);
			if (socket.m_Type != SocketType::INT && socket.m_Value >= 0.0f &&
				socket.m_Value <= 1.0f)
			{
				painter.m_DrawList->AddRectFilled
				(
					topLeft,
					ImVec2(topLeft.x + (bottomRight.x - topLeft.x) * fillFraction, bottomRight.y),
					WithAlpha(ThemeColor(ColorRole::ACCENT), 120),
					rounding
				);
			}

			if (socket.m_Type == SocketType::INT)
			{
				std::snprintf(text, sizeof(text), "%d", static_cast<int>(socket.m_Value));
			}
			else
			{
				std::snprintf(text, sizeof(text), "%.3f", static_cast<double>(socket.m_Value));
			}

			const f32 textWidth =
				painter.TextWidth(painter.m_Fonts->m_Monospace, VALUE_FONT_SIZE, text);

			painter.DrawText
			(
				painter.m_Fonts->m_Monospace,
				VALUE_FONT_SIZE,
				ImVec2
				(
					(topLeft.x + bottomRight.x) * 0.5f - textWidth * 0.5f,
					(topLeft.y + bottomRight.y) * 0.5f -
						FontPixelSize(VALUE_FONT_SIZE, painter.m_Zoom) * 0.5f
				),
				ThemeColor(ColorRole::TEXT),
				text
			);

			break;
		}
		}

		if (isHighlighted)
		{
			painter.m_DrawList->AddRect
			(
				topLeft,
				bottomRight,
				ThemeColor(ColorRole::ACCENT_HOVERED),
				rounding,
				0,
				1.5f
			);
		}
	}

	// Thumbnail of a node's own result: a gradient tile, a noise tile for textures, a lit sphere for shaders.
	void DrawPreview(const Painter& painter, ImVec2 a, ImVec2 b, const NodeRow& node, u32 seed)
	{
		const u32 baseColor = PackColor(node.m_PreviewColor);
		const f32 rounding = painter.ToScreenLength(5.0f);
		painter.m_DrawList->AddRectFilled(a, b, ThemeColor(ColorRole::NODE_FIELD), rounding);
		const ImVec2 ia(a.x + painter.ToScreenLength(1.0f), a.y + painter.ToScreenLength(1.0f));
		const ImVec2 ib(b.x - painter.ToScreenLength(1.0f), b.y - painter.ToScreenLength(1.0f));
		if (node.m_PreviewPixels && node.m_PreviewResolution > 0 &&
			!(node.m_Flags & NODE_PREVIEW_SPHERE))
		{
			// a square thumbnail centred in the tile, one rectangle per sample
			const f32 side = std::min(ib.x - ia.x, ib.y - ia.y);
			const f32 x0 = (ia.x + ib.x) * 0.5f - side * 0.5f;
			const f32 y0 = ia.y;
			const f32 cellSize = side / static_cast<f32>(node.m_PreviewResolution);
			for (u32 y = 0; y < node.m_PreviewResolution; ++y)
			{
				for (u32 x = 0; x < node.m_PreviewResolution; ++x)
				{
					const ImVec2 cellTopLeft
					(
						x0 + cellSize * static_cast<f32>(x),
						y0 + cellSize * static_cast<f32>(y)
					);

					painter.m_DrawList->AddRectFilled
					(
						cellTopLeft,
						ImVec2(cellTopLeft.x + cellSize + 0.5f, cellTopLeft.y + cellSize + 0.5f),
						node.m_PreviewPixels[y * node.m_PreviewResolution + x]
					);
				}
			}

			painter.m_DrawList->AddRect
			(
				ImVec2(x0, y0),
				ImVec2(x0 + side, y0 + side),
				WithAlpha(PACKED_BLACK, 90),
				0.0f,
				0,
				1.0f
			);

			return;
		}

		if (node.m_Category == NodeCategory::SHADER || (node.m_Flags & NODE_PREVIEW_SPHERE))
		{
			const ImVec2 center((ia.x + ib.x) * 0.5f, (ia.y + ib.y) * 0.5f);
			const f32 sphereRadius = (ib.y - ia.y) * 0.44f;
			painter.m_DrawList
				->AddCircleFilled(center, sphereRadius, ScaleBrightness(baseColor, 0.55f), 40);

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
				MixColors(baseColor, PACKED_WHITE, 0.38f),
				24
			);

			painter.m_DrawList->AddCircleFilled
			(
				ImVec2(center.x - sphereRadius * 0.38f, center.y - sphereRadius * 0.44f),
				sphereRadius * 0.14f,
				WithAlpha(PACKED_WHITE, 190),
				12
			);

			return;
		}

		if (node.m_Category == NodeCategory::TEXTURE)
		{
			constexpr u32 NOISE_COLUMN_COUNT = 16;
			constexpr u32 NOISE_ROW_COUNT = 6;
			const f32 cellWidth = (ib.x - ia.x) / static_cast<f32>(NOISE_COLUMN_COUNT);
			const f32 cellHeight = (ib.y - ia.y) / static_cast<f32>(NOISE_ROW_COUNT);
			for (u32 sphereRadius = 0; sphereRadius < NOISE_ROW_COUNT; ++sphereRadius)
			{
				for (u32 center = 0; center < NOISE_COLUMN_COUNT; ++center)
				{
					u32 hash =
						(center * 73856093u) ^ (sphereRadius * 19349663u) ^ (seed * 83492791u);

					hash ^= hash >> 13;
					hash *= 0x5bd1e995u;
					const f32 brightness = 0.45f + 0.8f * static_cast<f32>(hash & 0xffu) / 255.0f;
					const ImVec2 cellTopLeft
					(
						ia.x + cellWidth * static_cast<f32>(center),
						ia.y + cellHeight * static_cast<f32>(sphereRadius)
					);

					painter.m_DrawList->AddRectFilled
					(
						cellTopLeft,
						ImVec2(cellTopLeft.x + cellWidth + 0.5f, cellTopLeft.y + cellHeight + 0.5f),
						ScaleBrightness(baseColor, brightness)
					);
				}
			}

			return;
		}

		painter.m_DrawList->AddRectFilledMultiColor
		(
			ia,
			ib,
			ScaleBrightness(baseColor, 1.3f),
			ScaleBrightness(baseColor, 1.0f),
			ScaleBrightness(baseColor, 0.55f),
			MixColors(baseColor, PACKED_BLACK, 0.35f)
		);
	}

	void DrawCard(const Painter& painter, u32 nodeIndex)
	{
		const CanvasState& canvasState = *painter.m_State;
		const NodeRow& node = painter.m_Graph->m_Nodes[nodeIndex];
		const Rect& wr = canvasState.m_NodeLayouts[nodeIndex].m_Rect;
		const ImVec2 a = painter.ToScreen(wr.min);
		const ImVec2 b = painter.ToScreen(wr.max);
		const bool selected = canvasState.m_IsNodeSelected[nodeIndex] != 0;
		const bool isHovered = canvasState.m_HoveredNode == nodeIndex;
		const bool isBypassed = (node.m_Flags & NODE_BYPASSED) != 0;
		const bool isCollapsed = (node.m_Flags & NODE_COLLAPSED) != 0;
		const f32 rounding = painter.ToScreenLength(NODE_ROUNDING);
		const f32 headerH = painter.ToScreenLength(NODE_HEADER_HEIGHT);
		const u32 categoryColor = NodeCategoryColor(node.m_Category);

		// Outline colour by priority: selected, error, active, search match, hover, normal.
		u32 outlineColor = ThemeColor(ColorRole::NODE_BORDER);
		f32 outlineWidth = 1.0f;
		if (selected)
		{
			outlineColor = ThemeColor(ColorRole::SELECTION);
			outlineWidth = 2.0f;
		}
		else if (node.m_Flags & NODE_ERROR)
		{
			outlineColor = ThemeColor(ColorRole::STATUS_ERROR);
			outlineWidth = 2.0f;
		}
		else if (node.m_Flags & NODE_ACTIVE)
		{
			outlineColor = ThemeColor(ColorRole::ACTIVE_NODE);
			outlineWidth = 2.0f;
		}
		else if (node.m_Flags & NODE_SEARCH_MATCH)
		{
			outlineColor = ThemeColor(ColorRole::ACCENT);
			outlineWidth = 2.0f;
		}
		else if (isHovered)
		{
			outlineColor = ThemeColor(ColorRole::ACCENT_HOVERED);
		}

		const f32 shadowUnit = painter.ToScreenLength(1.0f);
		painter.m_DrawList->AddRectFilled
		(
			ImVec2(a.x - shadowUnit * 3.0f, a.y - shadowUnit),
			ImVec2(b.x + shadowUnit * 3.0f, b.y + shadowUnit * 8.0f),
			WithAlpha(PACKED_BLACK, 26),
			rounding + shadowUnit * 4.0f
		);

		painter.m_DrawList->AddRectFilled
		(
			ImVec2(a.x + shadowUnit, a.y + shadowUnit * 3.0f),
			ImVec2(b.x + shadowUnit, b.y + shadowUnit * 5.0f),
			ThemeColor(ColorRole::NODE_SHADOW),
			rounding
		);

		if (selected) // glow: two growing translucent outlines
		{
			const u32 glowColor = ThemeColor(ColorRole::ACCENT);
			painter.m_DrawList->AddRect
			(
				ImVec2(a.x - painter.ToScreenLength(3.0f), a.y - painter.ToScreenLength(3.0f)),
				ImVec2(b.x + painter.ToScreenLength(3.0f), b.y + painter.ToScreenLength(3.0f)),
				WithAlpha(glowColor, 70),
				rounding + painter.ToScreenLength(3.0f),
				0,
				2.0f
			);

			painter.m_DrawList->AddRect
			(
				ImVec2(a.x - painter.ToScreenLength(6.0f), a.y - painter.ToScreenLength(6.0f)),
				ImVec2(b.x + painter.ToScreenLength(6.0f), b.y + painter.ToScreenLength(6.0f)),
				WithAlpha(glowColor, 30),
				rounding + painter.ToScreenLength(6.0f),
				0,
				2.0f
			);
		}

		painter.m_DrawList->AddRectFilled
		(
			a,
			b,
			isBypassed ? ThemeColor(ColorRole::NODE_BODY_DISABLED)
					   : ThemeColor(ColorRole::NODE_BODY),
			rounding
		);

		const u32 headerColor =
			WithAlpha(ScaleBrightness(categoryColor, 0.9f), isBypassed ? 110 : 255);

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
				WithAlpha(PACKED_BLACK, 46),
				WithAlpha(PACKED_BLACK, 46)
			);

			painter.m_DrawList->AddLine
			(
				ImVec2(a.x + rounding, a.y + 0.5f),
				ImVec2(b.x - rounding, a.y + 0.5f),
				WithAlpha(PACKED_WHITE, 38),
				1.0f
			);
		}
		if (!isCollapsed)
		{
			painter.m_DrawList->AddLine
			(
				ImVec2(a.x, a.y + headerH),
				ImVec2(b.x, a.y + headerH),
				WithAlpha(PACKED_BLACK, 70),
				1.0f
			);
		}

		painter.m_DrawList->AddRect(a, b, outlineColor, rounding, 0, outlineWidth);

		// chevron
		const f32 cy = a.y + headerH * 0.5f;
		const f32 chevronX = a.x + painter.ToScreenLength(14.0f);
		const f32 chevronSize = painter.ToScreenLength(4.0f);
		const u32 chevronColor = WithAlpha(ThemeColor(ColorRole::SELECTION), 190);
		if (isCollapsed)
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

		// badge chip
		f32 titleRight = b.x - painter.ToScreenLength(10.0f);
		if (node.m_Badge && node.m_Badge[0])
		{
			const f32 badgeWidth =
				painter.TextWidth(painter.m_Fonts->m_Bold, BADGE_FONT_SIZE, node.m_Badge) +
				painter.ToScreenLength(12.0f);

			const ImVec2 badgeTopLeft
			(
				b.x - painter.ToScreenLength(10.0f) - badgeWidth,
				cy - painter.ToScreenLength(8.0f)
			);

			const ImVec2 badgeBottomRight
			(
				b.x - painter.ToScreenLength(10.0f),
				cy + painter.ToScreenLength(8.0f)
			);

			painter.m_DrawList->AddRectFilled
			(
				badgeTopLeft,
				badgeBottomRight,
				WithAlpha(PACKED_BLACK, 90),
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
				WithAlpha(ThemeColor(ColorRole::TEXT), 220),
				node.m_Badge
			);

			titleRight = badgeTopLeft.x - painter.ToScreenLength(6.0f);
		}

		if (node.m_Flags & NODE_ERROR)
		{
			const ImVec2 c(titleRight - painter.ToScreenLength(8.0f), cy);
			painter.m_DrawList->AddCircleFilled
			(
				c,
				painter.ToScreenLength(8.0f),
				ThemeColor(ColorRole::STATUS_ERROR),
				16
			);

			const f32 tw = painter.TextWidth(painter.m_Fonts->m_Bold, 12.0f, "!");
			painter.DrawText
			(
				painter.m_Fonts->m_Bold,
				12.0f,
				ImVec2(c.x - tw * 0.5f, c.y - FontPixelSize(12.0f, painter.m_Zoom) * 0.5f - 0.5f),
				ThemeColor(ColorRole::TITLE_BACKGROUND),
				"!"
			);

			titleRight = c.x - painter.ToScreenLength(12.0f);
		}
		else if (node.m_Flags & NODE_COMPILING)
		{
			const ImVec2 c(titleRight - painter.ToScreenLength(8.0f), cy);
			const f32 arcStartAngle = painter.m_TimeSeconds * 6.0f;
			painter.m_DrawList->PathArcTo
			(
				c,
				painter.ToScreenLength(6.0f),
				arcStartAngle,
				arcStartAngle + PI * 1.4f,
				14
			);

			painter.m_DrawList->PathStroke(ThemeColor(ColorRole::SELECTION), 0, 2.0f);
			titleRight = c.x - painter.ToScreenLength(12.0f);
		}

		const ImVec4 clip(a.x, a.y, titleRight, a.y + headerH);
		const f32 titleY = cy - FontPixelSize(TITLE_FONT_SIZE, painter.m_Zoom) * 0.5f - 0.5f;
		const u32 titleColor =
			isBypassed ? WithAlpha(ThemeColor(ColorRole::TEXT), 150) : ThemeColor(ColorRole::TEXT);

		painter.DrawClippedText
		(
			painter.m_Fonts->m_Bold,
			TITLE_FONT_SIZE,
			ImVec2(a.x + painter.ToScreenLength(26.0f), titleY),
			titleColor,
			node.m_Title,
			clip,
			isHovered
		);

		if (isBypassed)
		{
			const f32 tw = std::min
			(
				painter.TextWidth(painter.m_Fonts->m_Bold, TITLE_FONT_SIZE, node.m_Title),
				titleRight - a.x - painter.ToScreenLength(26.0f)
			);

			painter.m_DrawList->AddLine
			(
				ImVec2(a.x + painter.ToScreenLength(26.0f), cy),
				ImVec2(a.x + painter.ToScreenLength(26.0f) + tw, cy),
				titleColor,
				1.0f
			);
		}

		if (isCollapsed)
		{
			return;
		}

		// Rows: outputs first, then inputs.
		const u32 socketCount = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
		const f32 rowHeight = painter.ToScreenLength(NODE_ROW_HEIGHT);
		for (u32 socketOffset = 0; socketOffset < socketCount; ++socketOffset)
		{
			const u32 socketIndex = node.m_FirstSocket + socketOffset;
			if (socketIndex >= painter.m_Graph->m_Sockets.size())
			{
				break; // a card that claims more sockets than the view has
			}

			const SocketRow& socket = painter.m_Graph->m_Sockets[socketIndex];
			const bool isOutput = socketOffset < node.m_OutputCount;
			const ImVec2 socketScreenPosition =
				painter.ToScreen(canvasState.m_SocketPositions[socketIndex]);

			const bool isSocketHovered = canvasState.m_HoveredSocket == socketIndex;
			bool isDimmed = false;
			bool glowColor = false;
			if (painter.m_DraggedLinkType != INVALID_INDEX &&
				canvasState.m_LinkSourceSocket != socketIndex)
			{
				const bool isOppositeSide = (painter.m_IsLinkFromOutput && !isOutput) ||
					(!painter.m_IsLinkFromOutput && isOutput);

				const u32 draggedTypeId = painter.m_DraggedLinkType;
				const u32 socketTypeId = SocketTypeIdOf(socket);
				const bool isCompatible = isOppositeSide &&
					(painter.m_IsLinkFromOutput
						 ? AreTypeIdsCompatible(*painter.m_Graph, draggedTypeId, socketTypeId)
						 : AreTypeIdsCompatible(*painter.m_Graph, socketTypeId, draggedTypeId));

				isDimmed = !isCompatible;
				glowColor = isCompatible;
			}

			if (glowColor)
			{
				painter.m_DrawList->AddCircle
				(
					socketScreenPosition,
					painter.ToScreenLength(SOCKET_RADIUS + 4.0f),
					WithAlpha(ThemeColor(ColorRole::ACCENT_HOVERED), 220),
					20,
					2.0f
				);
			}

			DrawSocketShape
			(
				painter,
				socketScreenPosition,
				painter.ToScreenLength(SOCKET_RADIUS),
				socket,
				isSocketHovered,
				isDimmed
			);

			const f32 labelY = socketScreenPosition.y -
				FontPixelSize(LABEL_FONT_SIZE, painter.m_Zoom) * 0.5f - 0.5f;
			const u32 labelColor = isDimmed ? WithAlpha(ThemeColor(ColorRole::TEXT_DIMMED), 100)
											: ThemeColor(ColorRole::TEXT);

			if (isOutput)
			{
				const f32 tw =
					painter.TextWidth(painter.m_Fonts->m_Regular, LABEL_FONT_SIZE, socket.m_Name);

				painter.DrawText
				(
					painter.m_Fonts->m_Regular,
					LABEL_FONT_SIZE,
					ImVec2(b.x - painter.ToScreenLength(16.0f) - tw, labelY),
					labelColor,
					socket.m_Name
				);
			}
			else
			{
				const bool hasValueField =
					HasValueField(canvasState, *painter.m_Graph, socketIndex);

				const Rect field =
					hasValueField ? ValueFieldRect(canvasState, socketIndex) : Rect{};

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
					hasValueField && !isDimmed ? ThemeColor(ColorRole::TEXT_DIMMED) : labelColor,
					socket.m_Name,
					socketLabelClip,
					isHovered
				);

				const u32 fieldCount = hasValueField ? ComponentCountOf(socket) : 0u;
				for (u32 component = 0; component < fieldCount; ++component)
				{
					const bool isFieldHovered = canvasState.m_HoveredValueSocket == socketIndex &&
						canvasState.m_HoveredValueComponent == component;
					const bool isEdited = canvasState.m_ValueEdit.m_Socket == socketIndex &&
						canvasState.m_ValueEdit.m_Component == component;
					const bool isHighlighted =
						IsValueFieldEditable(socket.m_Type) && (isFieldHovered || isEdited);

					const Rect componentField = ValueFieldRect(canvasState, socketIndex, component);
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
		}

		if (node.m_Flags & NODE_SHOW_PREVIEW)
		{
			// At the bottom of the card, under however many rows the sockets take (NodeCardHeight).
			const f32 previewTop =
				b.y - painter.ToScreenLength(NODE_PREVIEW_HEIGHT + NODE_PADDING * 0.5f);

			DrawPreview
			(
				painter,
				ImVec2(a.x + painter.ToScreenLength(NODE_PADDING + 2.0f), previewTop),
				ImVec2
				(
					b.x - painter.ToScreenLength(NODE_PADDING + 2.0f),
					previewTop + painter.ToScreenLength(NODE_PREVIEW_HEIGHT)
				),
				node,
				nodeIndex
			);
		}
	}

	void DrawReroute(const Painter& painter, u32 index)
	{
		const CanvasState& canvasState = *painter.m_State;
		const NodeRow& node = painter.m_Graph->m_Nodes[index];
		const ImVec2 c = painter.ToScreen(RectCenter(canvasState.m_NodeLayouts[index].m_Rect));
		const bool hasOutput =
			node.m_OutputCount > 0 && node.m_FirstSocket < painter.m_Graph->m_Sockets.size();

		const SocketType type =
			hasOutput ? painter.m_Graph->m_Sockets[node.m_FirstSocket].m_Type : SocketType::FLOAT;
		const f32 radius = painter.ToScreenLength(REROUTE_SIZE * 0.5f);
		const bool selected = canvasState.m_IsNodeSelected[index] != 0;
		painter.m_DrawList->AddCircleFilled
		(
			c,
			radius + painter.ToScreenLength(2.0f),
			selected ? ThemeColor(ColorRole::SELECTION) : ThemeColor(ColorRole::CANVAS_BACKGROUND),
			14
		);

		painter.m_DrawList->AddCircleFilled(c, radius, SocketColor(type), 14);
		if (canvasState.m_HoveredNode == index)
		{
			painter.m_DrawList->AddCircle
			(
				c,
				radius + painter.ToScreenLength(4.0f),
				WithAlpha(ThemeColor(ColorRole::ACCENT_HOVERED), 200),
				16,
				1.5f
			);
		}
	}

	void DrawLinks(const Painter& painter, CanvasState& canvasState)
	{
		PROFILE_ZONE("ui.links");
		const GraphView& graphView = *painter.m_Graph;
		const Rect screenRect = ExpandRect
		(
			{ .min = FromImVec2(ToImVec2(painter.m_Origin)),
			  .max = painter.m_Origin + canvasState.m_ScreenSize },
			40.0f
		);

		u32 visibleLinkCount = 0;
		const u32 selectedLink = SelectedLink(canvasState, graphView);
		for (u32 linkIndex = 0; linkIndex < graphView.m_Links.size(); ++linkIndex)
		{
			const LinkRow& link = graphView.m_Links[linkIndex];
			if (!HasOwnedEnds(canvasState, link))
			{
				continue;
			}

			const Vec2 from = WorldToScreen
			(
				canvasState.m_View,
				painter.m_Origin,
				canvasState.m_SocketPositions[link.m_FromSocket]
			);

			const Vec2 to = WorldToScreen
			(
				canvasState.m_View,
				painter.m_Origin,
				canvasState.m_SocketPositions[link.m_ToSocket]
			);

			// Handles scale with the zoom, so the curve is built in screen space from screen endpoints.
			Bezier curve = MakeLinkCurve(from, to);
			const f32 handleLength = std::clamp
			(
				std::fabs(to.x - from.x) * 0.5f,
				MIN_LINK_HANDLE_LENGTH * painter.m_Zoom,
				MAX_LINK_HANDLE_LENGTH * painter.m_Zoom
			);

			curve.p1 = { .x = from.x + handleLength, .y = from.y };
			curve.p2 = { .x = to.x - handleLength, .y = to.y };
			if (!DoRectsOverlap(BezierBounds(curve), screenRect))
			{
				continue;
			}

			++visibleLinkCount;
			const SocketType fromType = graphView.m_Sockets[link.m_FromSocket].m_Type;
			const SocketType toType = graphView.m_Sockets[link.m_ToSocket].m_Type;
			// The selected link and the one a moved node is about to go into are outlined.
			const bool isOutlined =
				selectedLink == linkIndex || canvasState.m_InsertTarget.m_Link == linkIndex;
			const bool hot = isOutlined || canvasState.m_HoveredLink == linkIndex;
			const u32 fromNode = canvasState.m_SocketOwnerNodes[link.m_FromSocket];
			const u32 toNode = canvasState.m_SocketOwnerNodes[link.m_ToSocket];
			const bool isHighlighted =
				canvasState.m_IsNodeSelected[fromNode] || canvasState.m_IsNodeSelected[toNode];
			const u32 alpha = hot || isHighlighted ? 255 : LINK_ALPHA;
			f32 linkWidthScale = 1.0f;
			if (hot)
			{
				linkWidthScale = 1.6f;
			}
			else if (isHighlighted)
			{
				linkWidthScale = 1.3f;
			}

			const f32 width = std::max(LINK_WIDTH * painter.m_Zoom, 1.0f) * linkWidthScale;
			const u32 fromColor = WithAlpha
			(
				hot ? MixColors(SocketColor(fromType), PACKED_WHITE, 0.35f) : SocketColor(fromType),
				alpha
			);

			if (isOutlined)
			{
				StrokeBezier
				(
					painter,
					curve,
					ThemeColor(ColorRole::SELECTION),
					width + SELECTED_LINK_OUTLINE_WIDTH
				);
			}
			else if (isHighlighted || hot)
			{
				StrokeBezier(painter, curve, WithAlpha(PACKED_BLACK, 80), width + 3.0f);
			}

			if (fromType != toType)
			{
				Bezier left;
				Bezier right;
				SplitBezier(curve, left, right);
				StrokeBezier(painter, left, fromColor, width);
				StrokeBezier(painter, right, WithAlpha(SocketColor(toType), alpha), width);
			}
			else
			{
				StrokeBezier(painter, curve, fromColor, width);
			}
		}

		canvasState.m_Stats.m_VisibleLinkCount = visibleLinkCount;
	}

	u32 FindHoveredLink(const Painter& painter, const CanvasState& canvasState)
	{
		const GraphView& graphView = *painter.m_Graph;
		u32 bestLink = INVALID_INDEX;
		f32 bestDistance = LINK_HOVER_DISTANCE;
		const Vec2 mousePosition = FromImVec2(painter.m_MousePosition);
		for (u32 l = 0; l < graphView.m_Links.size(); ++l)
		{
			const LinkRow& link = graphView.m_Links[l];
			if (!HasOwnedEnds(canvasState, link))
			{
				continue;
			}

			const Vec2 from = WorldToScreen
			(
				canvasState.m_View,
				painter.m_Origin,
				canvasState.m_SocketPositions[link.m_FromSocket]
			);

			const Vec2 to = WorldToScreen
			(
				canvasState.m_View,
				painter.m_Origin,
				canvasState.m_SocketPositions[link.m_ToSocket]
			);

			Bezier curve = MakeLinkCurve(from, to);
			const f32 handle = std::clamp
			(
				std::fabs(to.x - from.x) * 0.5f,
				MIN_LINK_HANDLE_LENGTH * painter.m_Zoom,
				MAX_LINK_HANDLE_LENGTH * painter.m_Zoom
			);

			curve.p1 = { .x = from.x + handle, .y = from.y };
			curve.p2 = { .x = to.x - handle, .y = to.y };
			if (!ContainsPoint(ExpandRect(BezierBounds(curve), LINK_HOVER_DISTANCE), mousePosition))
			{
				continue;
			}

			const f32 distance = DistanceToBezier(curve, mousePosition, LINK_HOVER_SEGMENTS);
			if (distance < bestDistance)
			{
				bestDistance = distance;
				bestLink = l;
			}
		}

		return bestLink;
	}

	struct OverlayRects
	{
		Rect m_Minimap;
		Rect m_ZoomInButton;
		Rect m_ZoomOutButton;
		Rect m_FitButton;
	};

	OverlayRects ComputeOverlayRects(const CanvasState& canvasState, const CanvasOptions& options)
	{
		OverlayRects rects{};
		const Vec2 bottomRight = canvasState.m_ScreenOrigin + canvasState.m_ScreenSize;
		if (options.m_ShowMinimap)
		{
			rects.m_Minimap = MakeRect
			(
				{ .x = bottomRight.x - OVERLAY_MARGIN - MINIMAP_WIDTH,
				  .y = bottomRight.y - OVERLAY_MARGIN - MINIMAP_HEIGHT },
				{ .x = MINIMAP_WIDTH, .y = MINIMAP_HEIGHT }
			);
		}
		else
		{
			rects.m_Minimap = MakeRect
			(
				{ .x = bottomRight.x - OVERLAY_MARGIN, .y = bottomRight.y - OVERLAY_MARGIN },
				{ .x = 0.0f, .y = 0.0f }
			);
		}

		if (options.m_ShowOverlays)
		{
			const f32 x = rects.m_Minimap.min.x - 8.0f - ZOOM_BUTTON_SIZE;
			const f32 bottom = bottomRight.y - OVERLAY_MARGIN;
			rects.m_FitButton = MakeRect
			(
				{ .x = x, .y = bottom - ZOOM_BUTTON_SIZE },
				{ .x = ZOOM_BUTTON_SIZE, .y = ZOOM_BUTTON_SIZE }
			);

			rects.m_ZoomOutButton = MakeRect
			(
				{ .x = x, .y = bottom - ZOOM_BUTTON_SIZE * 2.0f - 4.0f },
				{ .x = ZOOM_BUTTON_SIZE, .y = ZOOM_BUTTON_SIZE }
			);

			rects.m_ZoomInButton = MakeRect
			(
				{ .x = x, .y = bottom - ZOOM_BUTTON_SIZE * 3.0f - 8.0f },
				{ .x = ZOOM_BUTTON_SIZE, .y = ZOOM_BUTTON_SIZE }
			);
		}

		return rects;
	}

	// Minimap mapping: world bounds (padded) to the minimap rectangle, aspect preserved.
	struct MinimapTransform
	{
		Vec2 m_Origin; // screen position of world bounds min
		f32 m_Scale = 1.0f;
		Rect m_World;
	};

	// The world rectangle the minimap shows when no minimap drag holds it still.
	Rect MinimapShownWorld(const CanvasState& canvasState, const Rect& viewWorld)
	{
		return ExpandRect(RectUnion(canvasState.m_Bounds, viewWorld), MINIMAP_WORLD_PADDING);
	}

	MinimapTransform MakeMinimapTransform(
		const CanvasState& canvasState,
		const Rect& minimapRect,
		const Rect& viewWorld
	)
	{
		MinimapTransform map;
		map.m_World = canvasState.m_DragType == DragType::MINIMAP
			? canvasState.m_MinimapWorld
			: MinimapShownWorld(canvasState, viewWorld);

		const Vec2 worldSize = RectSize(map.m_World);
		const Vec2 minimapSize = RectSize(minimapRect);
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

	Vec2 MinimapToWorld(const MinimapTransform& map, Vec2 screen)
	{
		return map.m_World.min + (screen - map.m_Origin) * (1.0f / map.m_Scale);
	}
	Vec2 WorldToMinimap(const MinimapTransform& map, Vec2 world)
	{
		return map.m_Origin + (world - map.m_World.min) * map.m_Scale;
	}

	enum class OverlayButtonKind : u8
	{
		ZOOM_IN,
		ZOOM_OUT,
		FIT,
	};

	void DrawOverlayButton(
		const Painter& painter,
		const Rect& rect,
		OverlayButtonKind kind,
		bool isHovered
	)
	{
		const ImVec2 a = ToImVec2(rect.min);
		const ImVec2 b = ToImVec2(rect.max);
		painter.m_DrawList->AddRectFilled
		(
			a,
			b,
			isHovered ? ThemeColor(ColorRole::BUTTON_HOVERED)
					  : ThemeColor(ColorRole::OVERLAY_BACKGROUND),
			7.0f
		);

		painter.m_DrawList->AddRect(a, b, ThemeColor(ColorRole::BORDER), 7.0f);
		const ImVec2 c((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
		const u32 iconColor = ThemeColor(ColorRole::TEXT);
		if (kind == OverlayButtonKind::ZOOM_IN ||
			kind == OverlayButtonKind::ZOOM_OUT) // plus, minus
		{
			painter.m_DrawList
				->AddLine(ImVec2(c.x - 5.0f, c.y), ImVec2(c.x + 5.0f, c.y), iconColor, 1.6f);

			if (kind == OverlayButtonKind::ZOOM_IN)
			{
				painter.m_DrawList
					->AddLine(ImVec2(c.x, c.y - 5.0f), ImVec2(c.x, c.y + 5.0f), iconColor, 1.6f);
			}
		}
		else // fit: four corner brackets
		{
			const f32 bracketHalfSize = 6.0f;
			const f32 bracketLength = 3.5f;
			const f32 signs[2] = { -1.0f, 1.0f };
			for (f32 signX : signs)
			{
				for (f32 signY : signs)
				{
					const ImVec2 corner
					(
						c.x + signX * bracketHalfSize,
						c.y + signY * bracketHalfSize
					);

					painter.m_DrawList->AddLine
					(
						corner,
						ImVec2(corner.x - signX * bracketLength, corner.y),
						iconColor,
						1.6f
					);

					painter.m_DrawList->AddLine
					(
						corner,
						ImVec2(corner.x, corner.y - signY * bracketLength),
						iconColor,
						1.6f
					);
				}
			}
		}
	}

	void DrawMinimap(
		const Painter& painter,
		const CanvasState& canvasState,
		const OverlayRects& overlays,
		Vec2 canvasSize
	)
	{
		PROFILE_ZONE("ui.minimap");
		const GraphView& graphView = *painter.m_Graph;
		const ImVec2 a = ToImVec2(overlays.m_Minimap.min);
		const ImVec2 b = ToImVec2(overlays.m_Minimap.max);
		painter.m_DrawList->AddRectFilled(a, b, ThemeColor(ColorRole::OVERLAY_BACKGROUND), 8.0f);
		const Rect viewWorld = VisibleWorldRect(canvasState.m_View, canvasSize);
		const MinimapTransform map =
			MakeMinimapTransform(canvasState, overlays.m_Minimap, viewWorld);

		painter.m_DrawList->PushClipRect(a, b, true);
		for (const FrameRow& frame : graphView.m_Frames)
		{
			const Vec2 frameMin = WorldToMinimap(map, frame.m_Position);
			const Vec2 frameMax = WorldToMinimap(map, frame.m_Position + frame.m_Size);
			painter.m_DrawList->AddRectFilled
			(
				ToImVec2(frameMin),
				ToImVec2(frameMax),
				WithAlpha(FrameColor(frame.m_NestingDepth), 45),
				2.0f
			);
		}

		const u32 nodeStride = graphView.m_Nodes.size() > MINIMAP_NODE_BUDGET
			? static_cast<u32>(graphView.m_Nodes.size() / MINIMAP_NODE_BUDGET) + 1
			: 1;
		for (u32 i = 0; i < graphView.m_Nodes.size(); i += nodeStride)
		{
			const Rect& nodeRect = canvasState.m_NodeLayouts[i].m_Rect;
			const Vec2 nodeMin = WorldToMinimap(map, nodeRect.min);
			const Vec2 nodeMax = WorldToMinimap(map, nodeRect.max);
			painter.m_DrawList->AddRectFilled
			(
				ToImVec2(nodeMin),
				ImVec2
				(
					std::max(nodeMax.x, nodeMin.x + 2.0f),
					std::max(nodeMax.y, nodeMin.y + 2.0f)
				),
				NodeCategoryColor(graphView.m_Nodes[i].m_Category),
				1.0f
			);
		}

		const Vec2 viewMin = WorldToMinimap(map, viewWorld.min);
		const Vec2 viewMax = WorldToMinimap(map, viewWorld.max);
		painter.m_DrawList->AddRectFilled
		(
			ToImVec2(viewMin),
			ToImVec2(viewMax),
			WithAlpha(ThemeColor(ColorRole::ACCENT), 26),
			2.0f
		);

		painter.m_DrawList->AddRect
		(
			ToImVec2(viewMin),
			ToImVec2(viewMax),
			ThemeColor(ColorRole::ACCENT),
			2.0f,
			0,
			1.5f
		);

		painter.m_DrawList->PopClipRect();
		painter.m_DrawList->AddRect(a, b, ThemeColor(ColorRole::BORDER), 8.0f);
	}

	void DrawStatusPill(const Painter& painter, const CanvasState& canvasState)
	{
		char text[128];
		std::snprintf
		(
			text,
			sizeof(text),
			"%d%%   %u nodes   %u links   |   right-drag pans",
			static_cast<int>(std::lround(canvasState.m_View.m_Zoom * 100.0f)),
			canvasState.m_Stats.m_NodeCount,
			canvasState.m_Stats.m_LinkCount
		);

		const f32 fontSize = 12.0f;
		const f32 fontPixelSize = fontSize;
		const ImVec2 textSize =
			painter.m_Fonts->m_Regular->CalcTextSizeA(fontPixelSize, FLT_MAX, 0.0f, text);

		const ImVec2 a
		(
			canvasState.m_ScreenOrigin.x + OVERLAY_MARGIN,
			canvasState.m_ScreenOrigin.y + canvasState.m_ScreenSize.y - OVERLAY_MARGIN -
				textSize.y - 12.0f
		);

		const ImVec2 b(a.x + textSize.x + 24.0f, a.y + textSize.y + 12.0f);
		painter.m_DrawList->AddRectFilled(a, b, ThemeColor(ColorRole::OVERLAY_BACKGROUND), 10.0f);
		painter.m_DrawList->AddRect(a, b, ThemeColor(ColorRole::BORDER), 10.0f);
		painter.m_DrawList->AddText
		(
			painter.m_Fonts->m_Regular,
			fontPixelSize,
			ImVec2(a.x + 12.0f, a.y + 6.0f),
			ThemeColor(ColorRole::TEXT_DIMMED),
			text
		);
	}

	void SelectSingleNode(CanvasState& canvasState, u32 node)
	{
		ClearSelection(canvasState);
		if (node != INVALID_INDEX)
		{
			canvasState.m_IsNodeSelected[node] = 1;
		}
	}

	// Select the frame and every node whose rectangle lies inside it, so dragging the frame moves its children.
	void SelectFrameWithChildren(CanvasState& canvasState, const GraphView& graphView, u32 frame)
	{
		const FrameRow& fr = graphView.m_Frames[frame];
		const Rect frameRect = MakeRect(fr.m_Position, fr.m_Size);
		canvasState.m_IsFrameSelected[frame] = 1;
		for (u32 i = 0; i < graphView.m_Nodes.size(); ++i)
		{
			if (ContainsRect(frameRect, canvasState.m_NodeLayouts[i].m_Rect))
			{
				canvasState.m_IsNodeSelected[i] = 1;
			}
		}

		for (u32 f = 0; f < graphView.m_Frames.size(); ++f)
		{
			if (f != frame &&
				ContainsRect
				(
					frameRect,
					MakeRect(graphView.m_Frames[f].m_Position, graphView.m_Frames[f].m_Size)
				))
			{
				canvasState.m_IsFrameSelected[f] = 1;
			}
		}
	}

	// Decides the (output, input) order of a finished link drag and reports it.
	void FinishLink(
		CanvasState& canvasState,
		const GraphView& graphView,
		u32 targetSocket,
		CanvasEvents& events
	)
	{
		const u32 sourceSocket = canvasState.m_LinkSourceSocket;
		if (targetSocket == INVALID_INDEX)
		{
			// Released on empty canvas (not over another node). A picked-up link is only removed; a new one offers to
			// create a node there.
			if (canvasState.m_DetachedLink != INVALID_INDEX)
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

		if (canvasState.m_DetachedLink != INVALID_INDEX &&
			targetSocket == graphView.m_Links[canvasState.m_DetachedLink].m_ToSocket)
		{
			return; // a picked-up link put back on its own input: nothing changed
		}

		const NodeRow& fromNode = graphView.m_Nodes[canvasState.m_SocketOwnerNodes[sourceSocket]];
		const bool fromIsOutput = (sourceSocket - fromNode.m_FirstSocket) < fromNode.m_OutputCount;
		const NodeRow& toNode = graphView.m_Nodes[canvasState.m_SocketOwnerNodes[targetSocket]];
		const bool toIsOutput = (targetSocket - toNode.m_FirstSocket) < toNode.m_OutputCount;
		if (fromIsOutput == toIsOutput ||
			canvasState.m_SocketOwnerNodes[sourceSocket] ==
				canvasState.m_SocketOwnerNodes[targetSocket])
		{
			return; // same side or same node: the drag is cancelled and a picked-up link stays
		}

		const u32 outputSocket = fromIsOutput ? sourceSocket : targetSocket;
		const u32 inputSocket = fromIsOutput ? targetSocket : sourceSocket;
		if (CanConnectSockets(graphView, outputSocket, inputSocket))
		{
			if (canvasState.m_DetachedLink != INVALID_INDEX)
			{
				events.m_MovedLinks.push_back({ .m_Link = canvasState.m_DetachedLink,
												.m_FromSocket = outputSocket,
												.m_ToSocket = inputSocket });
			}
			else
			{
				events.m_AddedLinks.push_back({ .m_FromSocket = outputSocket,
												.m_ToSocket = inputSocket });
			}
		}
	}

	bool IsPastClickThreshold(Vec2 screenDelta)
	{
		return std::fabs(screenDelta.x) > CLICK_THRESHOLD_PIXELS ||
			std::fabs(screenDelta.y) > CLICK_THRESHOLD_PIXELS;
	}

	// The socket the dragged link takes on the hovered card's body. A picked-up link over the card it was picked from
	// takes none, so that letting go there does not move it to another input.
	u32 HoveredBodyDropSocket(const CanvasState& canvasState, const GraphView& graphView)
	{
		const u32 node = canvasState.m_HoveredNode;
		if (canvasState.m_DetachedLink < graphView.m_Links.size())
		{
			const u32 pickedFrom = graphView.m_Links[canvasState.m_DetachedLink].m_ToSocket;
			if (pickedFrom < canvasState.m_SocketOwnerNodes.size() &&
				canvasState.m_SocketOwnerNodes[pickedFrom] == node)
			{
				return INVALID_INDEX;
			}
		}

		return BodyDropSocket(canvasState, graphView, node, canvasState.m_LinkSourceSocket);
	}

	// The link the running move would put its node into: only a node that is moved by itself goes into one.
	// `layoutShift` is what the move added to its offset since the cached layout was computed.
	LinkInsert FindMoveInsert(
		const CanvasState& canvasState,
		const GraphView& graphView,
		Vec2 layoutShift,
		Vec2 mouseWorld
	)
	{
		const u32 node = canvasState.m_PressedNode;
		const std::vector<u8>& frames = canvasState.m_IsFrameSelected;
		if (node >= canvasState.m_IsNodeSelected.size() || !canvasState.m_IsNodeSelected[node] ||
			SelectedNodeCount(canvasState) != 1 ||
			std::find(frames.begin(), frames.end(), u8(1)) != frames.end())
		{
			return {};
		}

		Rect nodeRect = canvasState.m_NodeLayouts[node].m_Rect;
		nodeRect.min = nodeRect.min + layoutShift;
		nodeRect.max = nodeRect.max + layoutShift;

		return FindLinkInsert(canvasState, graphView, node, nodeRect, mouseWorld);
	}

	// The keys that turn a click on a link or a socket into removing it: Alt alone.
	bool IsBreakClickHeld(const ImGuiIO& io)
	{
		return io.KeyAlt && !io.KeyCtrl && !io.KeyShift;
	}

	void ReportSocketLinkRemoval(const GraphView& graphView, u32 socket, CanvasEvents& events)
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

	void PanByScreenDelta(CanvasState& canvasState, Vec2 screenDelta)
	{
		canvasState.m_View.m_Pan =
			canvasState.m_View.m_Pan - screenDelta * (1.0f / canvasState.m_View.m_Zoom);
	}

	// How deep a cursor at `position` is in the edge zones of a canvas side from `low` to `high`: from -1 (at or beyond
	// `low`) through 0 (in neither zone) to 1 (at or beyond `high`).
	f32 EdgeZoneDepth(f32 position, f32 low, f32 high)
	{
		const f32 depthAtLow =
			std::clamp((low + EDGE_PAN_ZONE - position) / EDGE_PAN_ZONE, 0.0f, 1.0f);

		const f32 depthAtHigh =
			std::clamp((position - high + EDGE_PAN_ZONE) / EDGE_PAN_ZONE, 0.0f, 1.0f);

		return depthAtHigh - depthAtLow;
	}

	// The depth one axis pans with: beyond an edge it counts at once, inside an edge zone only after the cursor has stayed
	// there for EDGE_PAN_DELAY_SECONDS. `zoneSeconds` is that stay, which this frame adds to or ends.
	f32 EdgePanDepth(f32 position, f32 low, f32 high, f32 frameSeconds, f32& zoneSeconds)
	{
		const f32 depth = EdgeZoneDepth(position, low, high);
		const bool isBeyond = position < low || position >= high;
		if (depth == 0.0f || isBeyond)
		{
			zoneSeconds = 0.0f;

			return depth;
		}

		zoneSeconds += frameSeconds;

		return zoneSeconds >= EDGE_PAN_DELAY_SECONDS ? depth : 0.0f;
	}

	// A move, box select or link drag held at an edge of the canvas brings what lies beyond that edge into view.
	void PanAtCanvasEdge(CanvasState& canvasState, const ImGuiIO& io, Vec2 mouseScreen)
	{
		const DragType type = canvasState.m_DragType;
		const bool isGraphDrag =
			type == DragType::MOVE || type == DragType::BOX_SELECT || type == DragType::LINK;
		if (!isGraphDrag || !canvasState.m_WasDragged ||
			!ImGui::IsMouseDown(ImGuiMouseButton_Left) || !ImGui::IsMousePosValid())
		{
			canvasState.m_EdgeZoneSeconds = {};

			return;
		}

		const Vec2 low = canvasState.m_ScreenOrigin;
		const Vec2 high = low + canvasState.m_ScreenSize;
		const f32 seconds = std::min(io.DeltaTime, EDGE_PAN_MAX_FRAME_SECONDS);
		Vec2& zoneSeconds = canvasState.m_EdgeZoneSeconds;
		const Vec2 depth =
		{
			.x = EdgePanDepth(mouseScreen.x, low.x, high.x, seconds, zoneSeconds.x),
			.y = EdgePanDepth(mouseScreen.y, low.y, high.y, seconds, zoneSeconds.y),
		};

		// The graph moves away from the edge, so that the view moves toward it.
		PanByScreenDelta(canvasState, depth * (-EDGE_PAN_SPEED * seconds));
	}

	// Reports a right click (a right release without a drag) on what is hovered; an unselected node becomes selected.
	void RequestContextMenu(CanvasState& canvasState, Vec2 mouseWorld, CanvasEvents& events)
	{
		events.m_IsContextMenuRequested = true;
		events.m_ClickWorldPosition = mouseWorld;
		events.m_ContextMenuNode = canvasState.m_HoveredNode;
		events.m_ContextMenuSocket = canvasState.m_HoveredValueSocket;
		events.m_ContextMenuComponent = canvasState.m_HoveredValueComponent;
		if (canvasState.m_HoveredNode != INVALID_INDEX &&
			!canvasState.m_IsNodeSelected[canvasState.m_HoveredNode])
		{
			SelectSingleNode(canvasState, canvasState.m_HoveredNode);
			events.m_HasSelectionChanged = true;
		}
	}

	// The selection operation a click on a node asks for, from the held modifier keys.
	NodeClickOp NodeClickOpFromKeys(const ImGuiIO& io)
	{
		if (io.KeyCtrl && io.KeyShift)
		{
			return NodeClickOp::SET_ACTIVE;
		}

		if (io.KeyShift)
		{
			return NodeClickOp::ADD;
		}

		return io.KeyCtrl ? NodeClickOp::TOGGLE : NodeClickOp::SELECT_ONLY;
	}

	BoxSelectOp BoxSelectOpFromKeys(const ImGuiIO& io)
	{
		if (io.KeyCtrl)
		{
			return BoxSelectOp::INVERT;
		}

		if (io.KeyShift)
		{
			return BoxSelectOp::ADD;
		}

		return io.KeyAlt ? BoxSelectOp::REMOVE : BoxSelectOp::REPLACE;
	}

	// Whether an item is selected while a box select runs, from what was selected at the press and what the box covers.
	bool IsSelectedByBox(BoxSelectOp op, bool wasSelected, bool isCovered)
	{
		switch (op)
		{
		case BoxSelectOp::ADD: return wasSelected || isCovered;
		case BoxSelectOp::INVERT: return wasSelected != isCovered;
		case BoxSelectOp::REMOVE: return wasSelected && !isCovered;
		default: return isCovered;
		}
	}

	// Starts a drag that holds row indices of the drawn view: CancelStaleDrag compares what is recorded here.
	void BeginGraphDrag(CanvasState& canvasState, const GraphView& graphView, DragType type)
	{
		canvasState.m_DragType = type;
		canvasState.m_DragRevision = graphView.m_Revision;
		canvasState.m_DragSocketCount = static_cast<u32>(graphView.m_Sockets.size());
		canvasState.m_DragLinkCount = static_cast<u32>(graphView.m_Links.size());
		canvasState.m_IsDragChangeExpected = true;
	}

	// The left button went down on the hovered node. A plain or Shift press selects at once; Ctrl waits for the release
	// (toggle) or for a drag (add).
	void PressNode(
		CanvasState& canvasState,
		const GraphView& graphView,
		NodeClickOp op,
		CanvasEvents& events
	)
	{
		const u32 node = canvasState.m_HoveredNode;
		if (op == NodeClickOp::SET_ACTIVE)
		{
			events.m_NewActiveNode = node;
			canvasState.m_ActiveNode = node;
			if (!canvasState.m_IsNodeSelected[node])
			{
				// outside the selection the gesture only picks the previewed node: there is nothing to drag
				return;
			}
		}
		else if (op == NodeClickOp::ADD)
		{
			canvasState.m_IsNodeSelected[node] = 1;
			events.m_HasSelectionChanged = true;
		}
		else if (op == NodeClickOp::SELECT_ONLY && !canvasState.m_IsNodeSelected[node])
		{
			SelectSingleNode(canvasState, node);
			events.m_HasSelectionChanged = true;
		}

		canvasState.m_NodeClickOp = op;
		canvasState.m_PressedNode = node;
		BeginGraphDrag(canvasState, graphView, DragType::MOVE);
	}

	// The press on a node ended without a drag.
	void ClickNode(CanvasState& canvasState, CanvasEvents& events)
	{
		const u32 node = canvasState.m_PressedNode;
		if (canvasState.m_NodeClickOp == NodeClickOp::SELECT_ONLY)
		{
			// a click on one of several selected nodes keeps just that node
			SelectSingleNode(canvasState, node);

			events.m_HasSelectionChanged = true;
		}
		else if (canvasState.m_NodeClickOp == NodeClickOp::TOGGLE)
		{
			canvasState.m_IsNodeSelected[node] ^= 1;
			events.m_HasSelectionChanged = true;
		}
	}

	// A press on a value field selects its node, so that the Inspector shows what is being edited. A selected node keeps
	// the selection as it is; with Shift or Ctrl the node is added to it.
	void SelectPressedValueNode(
		CanvasState& canvasState,
		u32 node,
		bool isAdding,
		CanvasEvents& events
	)
	{
		if (node >= canvasState.m_IsNodeSelected.size() || canvasState.m_IsNodeSelected[node])
		{
			return;
		}

		if (!isAdding)
		{
			ClearSelection(canvasState);
		}

		canvasState.m_IsNodeSelected[node] = 1;
		events.m_HasSelectionChanged = true;
	}

	// A left press on empty canvas; the caller has set where the drag began.
	void BeginBoxSelect(
		CanvasState& canvasState,
		const GraphView& graphView,
		BoxSelectOp op,
		CanvasEvents& events
	)
	{
		canvasState.m_BoxSelectOp = op;
		canvasState.m_BoxBaseNodes = canvasState.m_IsNodeSelected;
		canvasState.m_BoxBaseFrames = canvasState.m_IsFrameSelected;
		canvasState.m_BoxBaseLink = canvasState.m_LinkSelection;
		canvasState.m_PressedLink = canvasState.m_HoveredLink;
		if (op == BoxSelectOp::REPLACE)
		{
			ClearSelection(canvasState);
			events.m_HasSelectionChanged = true;
		}

		BeginGraphDrag(canvasState, graphView, DragType::BOX_SELECT);
	}

	// Types whose fields hold a number that is dragged and typed (a vector has one field per component).
	bool IsNumberType(SocketType type)
	{
		return type == SocketType::FLOAT || type == SocketType::INT || type == SocketType::VECTOR;
	}

	// The value of the field being edited, `socket` its socket.
	void ReportValue(CanvasState& canvasState, u32 socket, f32 value, CanvasEvents& events)
	{
		events.m_EditedValueSocket = socket;
		events.m_EditedValueComponent = canvasState.m_ValueEdit.m_Component;
		events.m_EditedValue = value;
		canvasState.m_ValueEdit.m_IsOwnChangePending = true;
	}

	// Escape or a right click takes the running drag back: nothing moves or connects, a box select gives back the earlier
	// selection and a value drag reports the value it began with.
	void CancelDrag(CanvasState& canvasState, const GraphView& graphView, CanvasEvents& events)
	{
		if (canvasState.m_DragType == DragType::VALUE)
		{
			const ValueFieldEdit& edit = canvasState.m_ValueEdit;
			if (edit.m_Type == ValueEditType::DRAG && edit.m_Socket < graphView.m_Sockets.size() &&
				SocketComponent(graphView.m_Sockets[edit.m_Socket], edit.m_Component) !=
					edit.m_StartValue)
			{
				ReportValue(canvasState, edit.m_Socket, edit.m_StartValue, events);
			}

			EndValueEdit(canvasState);
		}

		if (canvasState.m_DragType == DragType::BOX_SELECT)
		{
			canvasState.m_IsNodeSelected = canvasState.m_BoxBaseNodes;
			canvasState.m_IsFrameSelected = canvasState.m_BoxBaseFrames;
			canvasState.m_LinkSelection = canvasState.m_BoxBaseLink;
			events.m_HasSelectionChanged = true;
		}

		EndDrag(canvasState);
	}

	// The left button is held on a value field: numbers follow the horizontal drag; a release without a drag toggles a
	// bool or opens the colour picker.
	void UpdateValueDrag(
		CanvasState& canvasState,
		const GraphView& graphView,
		Vec2 mouseScreen,
		CanvasEvents& events
	)
	{
		ValueFieldEdit& edit = canvasState.m_ValueEdit;
		if (edit.m_Type != ValueEditType::DRAG)
		{
			canvasState.m_DragType = DragType::NONE;

			return;
		}

		const u32 socketIndex = edit.m_Socket;
		const SocketRow& socket = graphView.m_Sockets[socketIndex];
		const bool isNumber = IsNumberType(socket.m_Type);
		const Vec2 fromStart = mouseScreen - canvasState.m_DragStart;
		if (isNumber ? std::fabs(fromStart.x) > CLICK_THRESHOLD_PIXELS
					 : IsPastClickThreshold(fromStart))
		{
			canvasState.m_WasDragged = true;
		}

		if (isNumber && canvasState.m_WasDragged)
		{
			const bool isWholeNumber = socket.m_Type == SocketType::INT;
			const f32 valuePerPixel = isWholeNumber ? INT_VALUE_PER_PIXEL : FLOAT_VALUE_PER_PIXEL;
			edit.m_DragPixels +=
				(mouseScreen.x - edit.m_DragMouseX) * ValueDragSpeedFactor(ImGui::GetIO().KeyShift);

			edit.m_DragMouseX = mouseScreen.x;
			const f32 unrounded = edit.m_StartValue + edit.m_DragPixels * valuePerPixel;
			const f32 value = isWholeNumber ? std::round(unrounded) : unrounded;
			if (value != SocketComponent(socket, edit.m_Component))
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
		if (isClick && socket.m_Type == SocketType::BOOL)
		{
			ReportValue(canvasState, socketIndex, socket.m_Value > 0.5f ? 0.0f : 1.0f, events);
		}

		EndValueEdit(canvasState);
		if (isClick && socket.m_Type == SocketType::COLOR)
		{
			BeginValueEdit(canvasState, graphView, socketIndex, ValueEditType::COLOR_PICKER);
		}
	}

	void FormatValueText(char* text, std::size_t capacity, const SocketRow& socket, u32 component)
	{
		if (socket.m_Type == SocketType::INT)
		{
			std::snprintf(text, capacity, "%d", static_cast<int>(socket.m_Value));
		}
		else
		{
			std::snprintf
			(
				text,
				capacity,
				"%.7g",
				static_cast<double>(SocketComponent(socket, component))
			);
		}
	}

	// Reports the typed text as the socket's value when it is a number that differs from what the input started with.
	void ReportTypedValue(CanvasState& canvasState, const SocketRow& socket, CanvasEvents& events)
	{
		const ValueFieldEdit& edit = canvasState.m_ValueEdit;
		char unchangedText[sizeof(edit.m_Text)];
		FormatValueText(unchangedText, sizeof(unchangedText), socket, edit.m_Component);
		char* textEnd = nullptr;
		const f32 parsed = std::strtof(edit.m_Text, &textEnd);
		const bool isNewNumber = textEnd != edit.m_Text && std::isfinite(parsed) &&
			std::strcmp(edit.m_Text, unchangedText) != 0;
		if (isNewNumber)
		{
			ReportValue
			(
				canvasState,
				edit.m_Socket,
				socket.m_Type == SocketType::INT ? std::round(parsed) : parsed,
				events
			);
		}
	}

	// Returns false when the typed input is finished: Enter commits the text, Escape drops it.
	bool DrawValueTextInput(CanvasState& canvasState, const SocketRow& socket, CanvasEvents& events)
	{
		ValueFieldEdit& edit = canvasState.m_ValueEdit;
		if (ImGui::IsWindowAppearing())
		{
			FormatValueText(edit.m_Text, sizeof(edit.m_Text), socket, edit.m_Component);
			ImGui::SetKeyboardFocusHere();
		}

		const bool isWholeNumber = socket.m_Type == SocketType::INT;
		const ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue |
			ImGuiInputTextFlags_AutoSelectAll |
			(isWholeNumber ? ImGuiInputTextFlags_CharsDecimal : ImGuiInputTextFlags_CharsScientific
			);

		ImGui::SetNextItemWidth(VALUE_INPUT_WIDTH);
		const bool isEntered = ImGui::InputText("##value", edit.m_Text, sizeof(edit.m_Text), flags);
		ui::ItemTooltip("Type a value and press Enter to apply it, or Escape to cancel.");
		if (!isEntered)
		{
			return !ImGui::IsKeyPressed(ImGuiKey_Escape, false);
		}

		ReportTypedValue(canvasState, socket, events);

		return false;
	}

	void DrawValueColorPicker(
		CanvasState& canvasState,
		const SocketRow& socket,
		CanvasEvents& events
	)
	{
		f32 channels[3] = { socket.m_Color.r, socket.m_Color.g, socket.m_Color.b };
		ImGui::SetNextItemWidth(VALUE_PICKER_WIDTH);
		const ValueDragInput dragInput = BeginValueDragWidget();
		const bool isPicked = ImGui::ColorPicker3("##color", channels);
		EndValueDragWidget(dragInput);
		ui::ItemTooltip("Choose a color for this input.");
		if (isPicked)
		{
			events.m_EditedColorSocket = canvasState.m_ValueEdit.m_Socket;
			events.m_EditedColor =
			{ .r = channels[0],
									 .g = channels[1],
									 .b = channels[2],
									 .a = socket.m_Color.a };

			canvasState.m_ValueEdit.m_IsOwnChangePending = true;
		}
	}

	// A typed input and a colour picker live in a popup.
	bool IsPopupValueEdit(const ValueFieldEdit& edit)
	{
		return edit.m_Type == ValueEditType::TEXT_INPUT ||
			edit.m_Type == ValueEditType::COLOR_PICKER;
	}

	// The popup of a typed input or a colour picker, under its field. It closes when the edit ends, and a click outside
	// it ends the edit, keeping what was typed.
	void DrawValuePopup(CanvasState& canvasState, const GraphView& graphView, CanvasEvents& events)
	{
		ValueFieldEdit& edit = canvasState.m_ValueEdit;
		bool isPopupEdit = IsPopupValueEdit(edit);
		if (isPopupEdit && !HasValueField(canvasState, graphView, edit.m_Socket))
		{
			EndValueEdit(canvasState);
			isPopupEdit = false;
		}

		if (isPopupEdit && edit.m_IsPopupOpenRequested)
		{
			const Rect field = ValueFieldRect(canvasState, edit.m_Socket, edit.m_Component);
			ImGui::SetNextWindowPos(ToImVec2(WorldToScreen
			(
				canvasState.m_View,
				canvasState.m_ScreenOrigin,
				{ .x = field.min.x, .y = field.max.y }
			)));

			ImGui::OpenPopup(VALUE_POPUP_NAME);
			edit.m_IsPopupOpenRequested = false;
		}

		if (!ImGui::BeginPopup(VALUE_POPUP_NAME))
		{
			if (isPopupEdit)
			{
				// Closed from outside, such as by a click elsewhere: only Escape drops what was typed.
				if (edit.m_Type == ValueEditType::TEXT_INPUT &&
					!ImGui::IsKeyPressed(ImGuiKey_Escape, false))
				{
					ReportTypedValue(canvasState, graphView.m_Sockets[edit.m_Socket], events);
				}

				EndValueEdit(canvasState);
			}

			return;
		}

		bool isOpen = isPopupEdit;
		if (edit.m_Type == ValueEditType::TEXT_INPUT)
		{
			isOpen = DrawValueTextInput(canvasState, graphView.m_Sockets[edit.m_Socket], events);
		}
		else if (edit.m_Type == ValueEditType::COLOR_PICKER)
		{
			DrawValueColorPicker(canvasState, graphView.m_Sockets[edit.m_Socket], events);
		}

		if (!isOpen)
		{
			ImGui::CloseCurrentPopup();
			if (isPopupEdit)
			{
				EndValueEdit(canvasState);
			}
		}

		ImGui::EndPopup();
	}

	const char* ValueFieldTooltip(SocketType type)
	{
		switch (type)
		{
		case SocketType::FLOAT:
		case SocketType::INT:
		case SocketType::VECTOR:
			return "Drag left or right to change (Shift: finer), double-click to type, right-click to reset.";
		case SocketType::BOOL: return "Click to switch on or off; right-click to reset.";
		case SocketType::COLOR: return "Click to pick a colour; right-click to reset.";
		default: return "Change this value in the Inspector; right-click to reset.";
		}
	}
} // namespace

namespace ui
{
	void RequestDragCancel(CanvasState& state)
	{
		state.m_DragCancelFrame = ImGui::GetFrameCount();
	}

	void DrawCanvas(
		CanvasState& canvasState,
		const GraphView& graphView,
		const CanvasOptions& options,
		CanvasEvents& events
	)
	{
		PROFILE_ZONE("ui.canvas");
		const u64 startMicroseconds = profile::CurrentTimeMicroseconds();
		ClearCanvasEvents(events);
		ImGuiIO& io = ImGui::GetIO();
		ImDrawList* drawList = ImGui::GetWindowDrawList();

		const ImVec2 origin = ImGui::GetCursorScreenPos();
		ImVec2 canvasSize = ImGui::GetContentRegionAvail();
		canvasSize.x = std::max(canvasSize.x, 64.0f);
		canvasSize.y = std::max(canvasSize.y, 64.0f);
		canvasState.m_ScreenOrigin = FromImVec2(origin);
		canvasState.m_ScreenSize = FromImVec2(canvasSize);

		ImGui::InvisibleButton
		(
			"##node_canvas",
			canvasSize,
			ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight |
				ImGuiButtonFlags_MouseButtonMiddle
		);

		const bool hovered = ImGui::IsItemHovered();
		// A right press closes an open popup; it must still reach the canvas.
		const bool isHoveredBelowPopup =
			ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup);

		const bool isFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) || hovered;

		CancelStaleDrag(canvasState, graphView);
		ComputeLayout(canvasState, graphView);
		// A selection that no longer holds is forgotten, so that it cannot come back later.
		if (SelectedLink(canvasState, graphView) == INVALID_INDEX)
		{
			canvasState.m_LinkSelection = {};
		}

		canvasState.m_Stats.m_NodeCount = static_cast<u32>(graphView.m_Nodes.size());
		canvasState.m_Stats.m_LinkCount = static_cast<u32>(graphView.m_Links.size());
		if (canvasState.m_IsFitPending)
		{
			FitView(canvasState, graphView, false);
			if (canvasState.m_View.m_Zoom < canvasState.m_InitialMinZoom &&
				!graphView.m_Nodes.empty())
			{
				canvasState.m_View.m_Zoom = canvasState.m_InitialMinZoom;
				canvasState.m_View = CenterViewOn
				(
					canvasState.m_View,
					canvasState.m_ScreenSize,
					RectCenter(canvasState.m_Bounds)
				);
			}

			canvasState.m_IsFitPending = false;
		}

		const Vec2 mouseScreen = FromImVec2(io.MousePos);
		const OverlayRects overlays = ComputeOverlayRects(canvasState, options);
		const bool isOverMinimap =
			options.m_ShowMinimap && ContainsPoint(overlays.m_Minimap, mouseScreen);

		const bool isOverZoomIn =
			options.m_ShowOverlays && ContainsPoint(overlays.m_ZoomInButton, mouseScreen);

		const bool isOverZoomOut =
			options.m_ShowOverlays && ContainsPoint(overlays.m_ZoomOutButton, mouseScreen);

		const bool isOverFitButton =
			options.m_ShowOverlays && ContainsPoint(overlays.m_FitButton, mouseScreen);

		const bool isOverOverlay =
			isOverMinimap || isOverZoomIn || isOverZoomOut || isOverFitButton;

		// --- touchpad pan -----------------------------------------------------------------------------------------
		Vec2 wheelPan = canvasState.m_WheelPan;
		f32 wheelZoom = canvasState.m_WheelZoom;
		if (!canvasState.m_HasWheelFrameTotals)
		{
			wheelPan = canvasState.m_DoesWheelPan ? Vec2{ .x = io.MouseWheelH, .y = io.MouseWheel }
												  : Vec2{};
			wheelZoom = canvasState.m_DoesWheelPan ? 0.0f : io.MouseWheel;
		}

		const bool hasWheelPan = wheelPan.x != 0.0f || wheelPan.y != 0.0f;
		if (hovered && hasWheelPan && !isOverMinimap)
		{
			// Dear ImGui counts both axes so that the content follows the sign of the wheel.
			PanByScreenDelta(canvasState, wheelPan * TOUCHPAD_PAN_PIXELS_PER_NOTCH);
			ComputeLayout(canvasState, graphView);
		}

		// --- zoom -------------------------------------------------------------------------------------------------
		if (hovered && wheelZoom != 0.0f && !isOverMinimap)
		{
			canvasState.m_View = ZoomAtCursor
			(
				canvasState.m_View,
				canvasState.m_ScreenOrigin,
				mouseScreen,
				wheelZoom
			);

			ComputeLayout(canvasState, graphView);
		}

		// Before the cursor's world position is read, so that what is being dragged stays with the cursor.
		PanAtCanvasEdge(canvasState, io, mouseScreen);

		// Bounded before the frame reads it, whoever set it (the caller, a fit, the wheel, an edge pan).
		canvasState.m_View = ClampViewPan(canvasState.m_View);

		const Vec2 mouseWorld =
			ScreenToWorld(canvasState.m_View, canvasState.m_ScreenOrigin, mouseScreen);

		const bool isIdle = canvasState.m_DragType == DragType::NONE ||
			canvasState.m_DragType == DragType::LINK ||
			(canvasState.m_DragType == DragType::RIGHT_BUTTON && !canvasState.m_WasDragged);

		Painter painter;
		painter.m_DrawList = drawList;
		painter.m_State = &canvasState;
		painter.m_Graph = &graphView;
		painter.m_Fonts = options.m_Context ? &GetFonts(*options.m_Context) : &GetFonts();
		painter.m_Origin = canvasState.m_ScreenOrigin;
		painter.m_Zoom = canvasState.m_View.m_Zoom;
		painter.m_VisibleWorldRect = VisibleWorldRect(canvasState.m_View, canvasState.m_ScreenSize);
		painter.m_TimeSeconds = static_cast<f32>(ImGui::GetTime());
		painter.m_MousePosition = io.MousePos;

		// --- hover ------------------------------------------------------------------------------------------------
		canvasState.m_HoveredNode = INVALID_INDEX;
		canvasState.m_HoveredSocket = INVALID_INDEX;
		canvasState.m_HoveredLink = INVALID_INDEX;
		canvasState.m_HoveredFrame = INVALID_INDEX;
		canvasState.m_HoveredValueSocket = INVALID_INDEX;
		canvasState.m_HoveredValueComponent = 0;
		if (hovered && isIdle && !isOverOverlay)
		{
			const f32 socketRadius = std::max(SOCKET_HIT_RADIUS * 0.8f, 9.0f / painter.m_Zoom);
			canvasState.m_HoveredSocket =
				HitTestSocket(canvasState, graphView, mouseWorld, socketRadius);

			canvasState.m_HoveredNode = HitTestNode(canvasState, graphView, mouseWorld);
			if (canvasState.m_DragType == DragType::LINK)
			{
				canvasState.m_HoveredSocket = LinkTargetSocket
				(
					canvasState,
					graphView,
					canvasState.m_HoveredSocket,
					canvasState.m_LinkSourceSocket
				);
			}

			if (canvasState.m_HoveredSocket != INVALID_INDEX)
			{
				canvasState.m_HoveredNode =
					canvasState.m_SocketOwnerNodes[canvasState.m_HoveredSocket];
			}
			else if (canvasState.m_DragType != DragType::LINK)
			{
				canvasState.m_HoveredValueSocket = HitTestValueField
				(
					canvasState,
					graphView,
					mouseWorld,
					&canvasState.m_HoveredValueComponent
				);
			}
			else if (canvasState.m_WasDragged ||
					 IsPastClickThreshold(mouseScreen - canvasState.m_DragStart))
			{
				// Over a card's body the live link snaps to the socket a release connects.
				canvasState.m_HoveredSocket = HoveredBodyDropSocket(canvasState, graphView);
			}

			if (canvasState.m_HoveredNode == INVALID_INDEX)
			{
				canvasState.m_HoveredFrame = HitTestFrameHeader(graphView, mouseWorld);
				if (canvasState.m_HoveredFrame == INVALID_INDEX &&
					canvasState.m_DragType == DragType::NONE)
				{
					canvasState.m_HoveredLink = FindHoveredLink(painter, canvasState);
				}
			}
		}

		// --- cancel -----------------------------------------------------------------------------------------------
		// A requested cancel lasts while the left button is still down, and for the frames its queued events need.
		const bool isCancelRequested = canvasState.m_DragCancelFrame != NO_DRAG_CANCEL &&
			(ImGui::IsMouseDown(ImGuiMouseButton_Left) ||
			 ImGui::GetFrameCount() - canvasState.m_DragCancelFrame <= DRAG_CANCEL_SETTLE_FRAMES);

		if (!isCancelRequested)
		{
			canvasState.m_DragCancelFrame = NO_DRAG_CANCEL;
		}

		// The right button of a right drag is that drag itself, so only Escape cancels it. A request leaves a pan alone:
		// the gesture that asked for it pans with the middle button.
		const bool isDragCancelled = canvasState.m_DragType != DragType::NONE &&
			((isCancelRequested && canvasState.m_DragType != DragType::PAN &&
			  canvasState.m_DragType != DragType::RIGHT_BUTTON) ||
			 ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
			 (canvasState.m_DragType != DragType::RIGHT_BUTTON &&
			  ImGui::IsMouseClicked(ImGuiMouseButton_Right)));

		if (isDragCancelled)
		{
			CancelDrag(canvasState, graphView, events);
			// the cards of a cancelled move are drawn where they were
			ComputeLayout(canvasState, graphView);
		}

		// --- mouse press ------------------------------------------------------------------------------------------
		const bool isSpaceHeld = ImGui::IsKeyDown(ImGuiKey_Space);
		const bool isLeftPressed =
			!isCancelRequested && ImGui::IsMouseClicked(ImGuiMouseButton_Left);

		const bool isLeftDoubleClicked =
			!isCancelRequested && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);

		if (hovered && canvasState.m_DragType == DragType::NONE)
		{
			if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle) || (isLeftPressed && isSpaceHeld))
			{
				canvasState.m_DragType = DragType::PAN;
			}
			else if (isLeftPressed)
			{
				canvasState.m_DragStart = mouseScreen;
				canvasState.m_DragStartWorld = mouseWorld;
				canvasState.m_WasDragged = false;
				canvasState.m_DragDelta = {};
				if (isOverZoomIn || isOverZoomOut)
				{
					canvasState.m_View = ZoomAtCursor
					(
						canvasState.m_View,
						canvasState.m_ScreenOrigin,
						canvasState.m_ScreenOrigin + canvasState.m_ScreenSize * 0.5f,
						isOverZoomIn ? 3.0f : -3.0f
					);
				}
				else if (isOverFitButton)
				{
					FitView(canvasState, graphView, false);
				}
				else if (isOverMinimap)
				{
					canvasState.m_MinimapWorld = MinimapShownWorld
					(
						canvasState,
						VisibleWorldRect(canvasState.m_View, canvasState.m_ScreenSize)
					);

					canvasState.m_DragType = DragType::MINIMAP;
				}
				else if (canvasState.m_HoveredSocket != INVALID_INDEX)
				{
					BeginGraphDrag(canvasState, graphView, DragType::LINK);
					canvasState.m_LinkSourceSocket = canvasState.m_HoveredSocket;
					canvasState.m_DetachedLink = INVALID_INDEX;
					canvasState.m_BreakSocket =
						IsBreakClickHeld(io) ? canvasState.m_HoveredSocket : INVALID_INDEX;
					const u32 feedingLink =
						canvasState.m_SocketInputLinks[canvasState.m_HoveredSocket];
					if (feedingLink !=
						INVALID_INDEX) // picking up the end of an existing link: drag its source instead
					{
						canvasState.m_DetachedLink = feedingLink;
						canvasState.m_LinkSourceSocket =
							graphView.m_Links[feedingLink].m_FromSocket;
					}
				}
				else if (canvasState.m_HoveredValueSocket != INVALID_INDEX)
				{
					// A press on a value field never moves the node and never starts a box select.
					const u32 socket = canvasState.m_HoveredValueSocket;
					SelectPressedValueNode
					(
						canvasState,
						canvasState.m_SocketOwnerNodes[socket],
						io.KeyShift || io.KeyCtrl,
						events
					);

					if (IsValueFieldEditable(graphView.m_Sockets[socket].m_Type))
					{
						BeginValueEdit
						(
							canvasState,
							graphView,
							socket,
							ValueEditType::DRAG,
							canvasState.m_HoveredValueComponent
						);

						canvasState.m_ValueEdit.m_DragMouseX = mouseScreen.x;
						canvasState.m_DragType = DragType::VALUE;
					}
				}
				else if (canvasState.m_HoveredNode != INVALID_INDEX)
				{
					PressNode(canvasState, graphView, NodeClickOpFromKeys(io), events);
				}
				else if (canvasState.m_HoveredFrame != INVALID_INDEX)
				{
					if (!io.KeyShift && !io.KeyCtrl)
					{
						ClearSelection(canvasState);
					}

					SelectFrameWithChildren(canvasState, graphView, canvasState.m_HoveredFrame);
					canvasState.m_PressedNode = INVALID_INDEX;
					BeginGraphDrag(canvasState, graphView, DragType::MOVE);
					events.m_HasSelectionChanged = true;
				}
				else
				{
					BeginBoxSelect(canvasState, graphView, BoxSelectOpFromKeys(io), events);
				}
			}

			if (isLeftDoubleClicked && canvasState.m_HoveredNode == INVALID_INDEX &&
				canvasState.m_HoveredSocket == INVALID_INDEX && !isOverOverlay)
			{
				events.m_WasEmptyDoubleClicked = true;
				events.m_ClickWorldPosition = mouseWorld;
			}

			if (isLeftDoubleClicked && !isSpaceHeld &&
				canvasState.m_HoveredValueSocket != INVALID_INDEX &&
				IsNumberType(graphView.m_Sockets[canvasState.m_HoveredValueSocket].m_Type))
			{
				EndValueEdit(canvasState);
				BeginValueEdit
				(
					canvasState,
					graphView,
					canvasState.m_HoveredValueSocket,
					ValueEditType::TEXT_INPUT,
					canvasState.m_HoveredValueComponent
				);
			}
		}

		// A left press that closes a popup (a menu, the add-node search) does not count as hovering the canvas. On empty
		// canvas it still starts a box select; nothing is hit-tested for hover under a popup, so it is tested here. The
		// press that closes the popup of a value only ends that edit: the selection stays.
		if (!hovered && isHoveredBelowPopup && canvasState.m_DragType == DragType::NONE &&
			!isOverOverlay && !isSpaceHeld && !IsPopupValueEdit(canvasState.m_ValueEdit) &&
			isLeftPressed && HitTestNode(canvasState, graphView, mouseWorld) == INVALID_INDEX &&
			HitTestFrameHeader(graphView, mouseWorld) == INVALID_INDEX)
		{
			canvasState.m_DragStart = mouseScreen;
			canvasState.m_DragStartWorld = mouseWorld;
			canvasState.m_WasDragged = false;
			BeginBoxSelect(canvasState, graphView, BoxSelectOpFromKeys(io), events);
		}

		// A physical right click that cancelled a drag starts nothing. A requested cancel can accompany a touch click.
		if ((!isDragCancelled || isCancelRequested) && canvasState.m_DragType == DragType::NONE &&
			isHoveredBelowPopup && !isOverOverlay && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
		{
			canvasState.m_DragType = DragType::RIGHT_BUTTON;
			canvasState.m_DragStart = mouseScreen;
			canvasState.m_WasDragged = false;
		}

		// --- drag update and release ------------------------------------------------------------------------------
		const bool isLeftButtonDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);
		switch (canvasState.m_DragType)
		{
		case DragType::PAN:
			PanByScreenDelta(canvasState, FromImVec2(io.MouseDelta));
			ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
			if (!ImGui::IsMouseDown(ImGuiMouseButton_Middle) && !isLeftButtonDown)
			{
				canvasState.m_DragType = DragType::NONE;
			}

			break;
		case DragType::RIGHT_BUTTON:
		{
			const Vec2 fromStart = mouseScreen - canvasState.m_DragStart;
			Vec2 panDelta = FromImVec2(io.MouseDelta);
			if (!canvasState.m_WasDragged && IsPastClickThreshold(fromStart))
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
				if (!canvasState.m_WasDragged && hovered && !isOverOverlay)
				{
					RequestContextMenu(canvasState, mouseWorld, events);
				}

				canvasState.m_DragType = DragType::NONE;
			}

			break;
		}
		case DragType::VALUE: UpdateValueDrag(canvasState, graphView, mouseScreen, events); break;
		case DragType::MOVE:
		{
			Vec2 delta = mouseWorld - canvasState.m_DragStartWorld;
			// A click is judged on the screen: zooming under a still cursor does not turn a press into a drag.
			if (IsPastClickThreshold(mouseScreen - canvasState.m_DragStart))
			{
				canvasState.m_WasDragged = true;
			}

			if (canvasState.m_WasDragged)
			{
				// A press that did not select its node (Ctrl) adds it once it becomes a drag.
				const u32 pressedNode = canvasState.m_PressedNode;
				if (pressedNode < canvasState.m_IsNodeSelected.size() &&
					!canvasState.m_IsNodeSelected[pressedNode])
				{
					canvasState.m_IsNodeSelected[pressedNode] = 1;
					events.m_HasSelectionChanged = true;
				}

				if (io.KeyCtrl)
				{
					delta =
					{ .x = std::round(delta.x / SNAP_STEP) * SNAP_STEP,
							  .y = std::round(delta.y / SNAP_STEP) * SNAP_STEP };
				}

				const Vec2 layoutShift = delta - canvasState.m_DragDelta;
				canvasState.m_DragDelta = delta;
				// Nothing is put into a link by a release outside the canvas, on an overlay, or with Alt held. Alt pressed
				// during the move does nothing else: the keys of the press decide about links and the selection.
				canvasState.m_InsertTarget = hovered && !isOverOverlay && !io.KeyAlt
					? FindMoveInsert(canvasState, graphView, layoutShift, mouseWorld)
					: LinkInsert{};
			}

			if (!isLeftButtonDown)
			{
				if (canvasState.m_WasDragged)
				{
					events.m_NodeInsert = canvasState.m_InsertTarget;
					for (u32 i = 0; i < canvasState.m_IsNodeSelected.size(); ++i)
					{
						if (canvasState.m_IsNodeSelected[i])
						{
							events.m_MovedNodes.push_back(i);
						}
					}

					for (u32 f = 0; f < canvasState.m_IsFrameSelected.size(); ++f)
					{
						if (canvasState.m_IsFrameSelected[f])
						{
							events.m_MovedFrames.push_back(f);
						}
					}

					events.m_MoveDelta = canvasState.m_DragDelta;
				}
				else if (canvasState.m_PressedNode < canvasState.m_IsNodeSelected.size())
				{
					ClickNode(canvasState, events);
				}

				canvasState.m_DragType = DragType::NONE;
				canvasState.m_DragDelta = {};
				canvasState.m_InsertTarget = {};
				canvasState.m_PressedNode = INVALID_INDEX;
			}

			break;
		}
		case DragType::BOX_SELECT:
		{
			if (IsPastClickThreshold(mouseScreen - canvasState.m_DragStart))
			{
				canvasState.m_WasDragged = true;
			}

			const Rect box = MakeRectFromCorners(canvasState.m_DragStartWorld, mouseWorld);
			for (u32 i = 0; i < canvasState.m_IsNodeSelected.size(); ++i)
			{
				const u8 wasSelected =
					i < canvasState.m_BoxBaseNodes.size() ? canvasState.m_BoxBaseNodes[i] : u8(0);

				const bool isCovered = DoRectsOverlap(box, canvasState.m_NodeLayouts[i].m_Rect);
				canvasState.m_IsNodeSelected[i] =
					IsSelectedByBox(canvasState.m_BoxSelectOp, wasSelected != 0, isCovered) ? 1 : 0;
			}

			for (u32 f = 0; f < canvasState.m_IsFrameSelected.size(); ++f)
			{
				const u8 wasSelected =
					f < canvasState.m_BoxBaseFrames.size() ? canvasState.m_BoxBaseFrames[f] : u8(0);

				const Rect frameRect =
					MakeRect(graphView.m_Frames[f].m_Position, graphView.m_Frames[f].m_Size);

				const bool isCovered = ContainsRect(box, frameRect);
				canvasState.m_IsFrameSelected[f] =
					IsSelectedByBox(canvasState.m_BoxSelectOp, wasSelected != 0, isCovered) ? 1 : 0;
			}

			if (!isLeftButtonDown)
			{
				// A click on a link selects it, or removes it with Alt; the same press with a drag was a box select.
				if (!canvasState.m_WasDragged &&
					canvasState.m_PressedLink < graphView.m_Links.size())
				{
					if (canvasState.m_BoxSelectOp == BoxSelectOp::REPLACE)
					{
						SelectLink(canvasState, graphView, canvasState.m_PressedLink);
					}
					else if (canvasState.m_BoxSelectOp == BoxSelectOp::REMOVE)
					{
						events.m_RemovedLinks.push_back(canvasState.m_PressedLink);
					}
				}

				events.m_HasSelectionChanged = true;
				canvasState.m_DragType = DragType::NONE;
				canvasState.m_PressedLink = INVALID_INDEX;
			}

			break;
		}
		case DragType::LINK:
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			if (IsPastClickThreshold(mouseScreen - canvasState.m_DragStart))
			{
				canvasState.m_WasDragged = true;
			}

			if (!isLeftButtonDown)
			{
				const u32 targetSocket = canvasState.m_HoveredSocket;
				// Nothing is hovered outside the canvas, under another window or on an overlay either: a release there
				// leaves the graph as it was.
				const bool isOverEmptyCanvas =
					hovered && !isOverOverlay && canvasState.m_HoveredNode == INVALID_INDEX;
				if (!canvasState.m_WasDragged && canvasState.m_BreakSocket != INVALID_INDEX)
				{
					ReportSocketLinkRemoval(graphView, canvasState.m_BreakSocket, events);
				}
				else if (targetSocket != INVALID_INDEX || isOverEmptyCanvas)
				{
					FinishLink(canvasState, graphView, targetSocket, events);
				}

				canvasState.m_DragType = DragType::NONE;
				canvasState.m_LinkSourceSocket = INVALID_INDEX;
				canvasState.m_DetachedLink = INVALID_INDEX;
				canvasState.m_BreakSocket = INVALID_INDEX;
			}

			break;
		case DragType::MINIMAP:
		{
			const MinimapTransform map = MakeMinimapTransform
			(
				canvasState,
				overlays.m_Minimap,
				VisibleWorldRect(canvasState.m_View, canvasState.m_ScreenSize)
			);

			if (ImGui::IsMousePosValid())
			{
				// A cursor outside the minimap stands for its nearest edge.
				const Vec2 cursor =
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

				canvasState.m_View = CenterViewOn
				(
					canvasState.m_View,
					canvasState.m_ScreenSize,
					MinimapToWorld(map, cursor)
				);
			}

			if (!isLeftButtonDown)
			{
				canvasState.m_DragType = DragType::NONE;
			}

			break;
		}
		case DragType::NONE:
		default: break;
		}

		// --- keys ---------------------------------------------------------------------------------------------------
		if (isFocused && !io.WantTextInput && !IsPopupValueEdit(canvasState.m_ValueEdit))
		{
			if (ImGui::IsKeyPressed(ImGuiKey_Home, false))
			{
				FitView(canvasState, graphView, false);
			}

			if (ImGui::IsKeyPressed(ImGuiKey_Period, false))
			{
				FitView(canvasState, graphView, true);
			}

			if (!io.KeyAlt && !io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_A, false)) // A or Ctrl+A
			{
				SelectAll(canvasState, graphView);
				events.m_HasSelectionChanged = true;
			}
			if (io.KeyAlt && !io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_A, false))
			{
				ClearSelection(canvasState);
				events.m_HasSelectionChanged = true;
			}

			// With Ctrl or Alt held the keys are other chords (Ctrl+X cuts, Ctrl+Delete reconnects) and delete nothing.
			const bool isDeleteKey = !io.KeyCtrl && !io.KeyAlt &&
				(ImGui::IsKeyPressed(ImGuiKey_Delete, false) ||
				 ImGui::IsKeyPressed(ImGuiKey_X, false));

			if (isDeleteKey)
			{
				const u32 selectedLink = SelectedLink(canvasState, graphView);
				if (selectedLink != INVALID_INDEX)
				{
					events.m_RemovedLinks.push_back(selectedLink);
					canvasState.m_LinkSelection = {};
				}
				else
				{
					events.m_IsDeleteRequested = true;
				}
			}

			if (io.KeyShift && !io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_A, false))
			{
				events.m_IsAddNodeRequested = true;
				events.m_ClickWorldPosition = mouseWorld;
			}

			if (!io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_M, false))
			{
				events.m_IsBypassRequested = true;
			}

			if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_J, false))
			{
				events.m_IsFrameSelectionRequested = true;
			}

			// The clipboard keys and "delete and reconnect" wait for a drag to end: the nodes they add or remove would end it
			// and lose what it did.
			const bool isDragIdle = canvasState.m_DragType == DragType::NONE;
			// Ctrl+Alt is AltGr on some keyboards, which types a character.
			const bool isControlChord = isDragIdle && io.KeyCtrl && !io.KeyAlt && !io.KeyShift;
			if (isControlChord && ImGui::IsKeyPressed(ImGuiKey_C, false))
			{
				events.m_IsCopyRequested = true;
			}

			if (isControlChord && ImGui::IsKeyPressed(ImGuiKey_X, false))
			{
				events.m_IsCutRequested = true;
			}

			if (isControlChord && ImGui::IsKeyPressed(ImGuiKey_V, false))
			{
				events.m_IsPasteRequested = true;
				events.m_IsPointerOnCanvas = hovered && !isOverOverlay;
				events.m_ClickWorldPosition = mouseWorld;
			}

			const bool isReconnectKeyPressed = ImGui::IsKeyPressed(ImGuiKey_Delete, false) ||
				ImGui::IsKeyPressed(ImGuiKey_Backspace, false);

			if (isControlChord && isReconnectKeyPressed)
			{
				events.m_IsDeleteAndReconnectRequested = true;
			}

			// Shift+D or Ctrl+D
			const bool isDuplicateChord = isDragIdle && !io.KeyAlt && io.KeyCtrl != io.KeyShift;
			if (isDuplicateChord && ImGui::IsKeyPressed(ImGuiKey_D, false))
			{
				events.m_IsDuplicateRequested = true;
			}
		}

		// a drag, a button or a key may have moved it
		canvasState.m_View = ClampViewPan(canvasState.m_View);

		// --- draw -------------------------------------------------------------------------------------------------
		drawList
			->PushClipRect(origin, ImVec2(origin.x + canvasSize.x, origin.y + canvasSize.y), true);

		drawList->AddRectFilled
		(
			origin,
			ImVec2(origin.x + canvasSize.x, origin.y + canvasSize.y),
			ThemeColor(ColorRole::CANVAS_BACKGROUND)
		);

		if (options.m_ShowGrid)
		{
			DrawGrid(painter);
		}

		DrawFrames(painter);
		DrawLinks(painter, canvasState);

		if (canvasState.m_DragType == DragType::LINK &&
			canvasState.m_LinkSourceSocket != INVALID_INDEX)
		{
			painter.m_DraggedLinkType =
				SocketTypeIdOf(graphView.m_Sockets[canvasState.m_LinkSourceSocket]);

			const NodeRow& fromNode =
				graphView.m_Nodes[canvasState.m_SocketOwnerNodes[canvasState.m_LinkSourceSocket]];
			painter.m_IsLinkFromOutput =
				(canvasState.m_LinkSourceSocket - fromNode.m_FirstSocket) < fromNode.m_OutputCount;
		}

		{
			PROFILE_ZONE("ui.cards");
			u32 visibleNodeCount = 0;
			for (u32 i = 0; i < graphView.m_Nodes.size(); ++i)
			{
				if (!DoRectsOverlap
					(
						ExpandRect(canvasState.m_NodeLayouts[i].m_Rect, 12.0f),
						painter.m_VisibleWorldRect
					))
				{
					continue;
				}

				++visibleNodeCount;
				if (graphView.m_Nodes[i].m_Flags & NODE_REROUTE)
				{
					DrawReroute(painter, i);
				}
				else
				{
					DrawCard(painter, i);
				}
			}

			canvasState.m_Stats.m_VisibleNodeCount = visibleNodeCount;
		}

		if (canvasState.m_DragType == DragType::LINK &&
			canvasState.m_LinkSourceSocket != INVALID_INDEX) // the live link
		{
			const Vec2 from = WorldToScreen
			(
				canvasState.m_View,
				canvasState.m_ScreenOrigin,
				canvasState.m_SocketPositions[canvasState.m_LinkSourceSocket]
			);

			Vec2 to = mouseScreen;
			if (canvasState.m_HoveredSocket != INVALID_INDEX &&
				canvasState.m_HoveredSocket != canvasState.m_LinkSourceSocket)
			{
				to = WorldToScreen
				(
					canvasState.m_View,
					canvasState.m_ScreenOrigin,
					canvasState.m_SocketPositions[canvasState.m_HoveredSocket]
				);
			}

			const Vec2 outputEnd = painter.m_IsLinkFromOutput ? from : to;
			const Vec2 inputEnd = painter.m_IsLinkFromOutput ? to : from;
			Bezier curve = MakeLinkCurve(outputEnd, inputEnd);
			const f32 handle = std::clamp
			(
				std::fabs(inputEnd.x - outputEnd.x) * 0.5f,
				MIN_LINK_HANDLE_LENGTH * painter.m_Zoom,
				MAX_LINK_HANDLE_LENGTH * painter.m_Zoom
			);

			curve.p1 = { .x = outputEnd.x + handle, .y = outputEnd.y };
			curve.p2 = { .x = inputEnd.x - handle, .y = inputEnd.y };
			const u32 color =
				SocketColor(graphView.m_Sockets[canvasState.m_LinkSourceSocket].m_Type);

			StrokeBezier
			(
				painter,
				curve,
				WithAlpha(PACKED_BLACK, 90),
				LINK_WIDTH * painter.m_Zoom + 3.0f
			);

			StrokeBezier(painter, curve, color, std::max(LINK_WIDTH * painter.m_Zoom, 1.5f) + 0.5f);
		}

		if (canvasState.m_DragType == DragType::BOX_SELECT)
		{
			const Vec2 start = WorldToScreen
			(
				canvasState.m_View,
				canvasState.m_ScreenOrigin,
				canvasState.m_DragStartWorld
			);

			const Rect box = MakeRectFromCorners(start, mouseScreen);
			drawList->AddRectFilled
			(
				ToImVec2(box.min),
				ToImVec2(box.max),
				WithAlpha(ThemeColor(ColorRole::ACCENT), 36),
				2.0f
			);

			drawList->AddRect
			(
				ToImVec2(box.min),
				ToImVec2(box.max),
				WithAlpha(ThemeColor(ColorRole::ACCENT), 200),
				2.0f,
				0,
				1.0f
			);
		}

		if (graphView.m_Nodes.empty() && graphView.m_Frames.empty() && options.m_EmptyHint)
		{
			const ImVec2 ts = painter.m_Fonts->m_Regular
								  ->CalcTextSizeA(15.0f, FLT_MAX, 0.0f, options.m_EmptyHint);

			drawList->AddText
			(
				painter.m_Fonts->m_Regular,
				15.0f,
				ImVec2
				(
					origin.x + (canvasSize.x - ts.x) * 0.5f,
					origin.y + (canvasSize.y - ts.y) * 0.5f
				),
				ThemeColor(ColorRole::TEXT_DIMMED),
				options.m_EmptyHint
			);
		}

		if (options.m_ShowOverlays)
		{
			DrawStatusPill(painter, canvasState);
			DrawOverlayButton
			(
				painter,
				overlays.m_ZoomInButton,
				OverlayButtonKind::ZOOM_IN,
				isOverZoomIn
			);

			DrawOverlayButton
			(
				painter,
				overlays.m_ZoomOutButton,
				OverlayButtonKind::ZOOM_OUT,
				isOverZoomOut
			);

			DrawOverlayButton
			(
				painter,
				overlays.m_FitButton,
				OverlayButtonKind::FIT,
				isOverFitButton
			);
		}

		if (options.m_ShowMinimap)
		{
			DrawMinimap(painter, canvasState, overlays, canvasState.m_ScreenSize);
		}

		drawList->PopClipRect();

		// Tooltips (drawn through ImGui windows, so after the clip rectangle is popped).
		const bool isIdleOverCanvas = hovered && canvasState.m_DragType == DragType::NONE;
		// The cursor over a value field says it can be edited, with or without tooltips.
		if (isIdleOverCanvas && canvasState.m_HoveredSocket == INVALID_INDEX &&
			canvasState.m_HoveredValueSocket != INVALID_INDEX)
		{
			const SocketType type = graphView.m_Sockets[canvasState.m_HoveredValueSocket].m_Type;
			if (IsValueFieldEditable(type))
			{
				ImGui::SetMouseCursor
				(
					IsNumberType(type) ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_Hand
				);
			}
		}

		if (isIdleOverCanvas && AreTooltipsShown())
		{
			if (painter.m_ClippedTextTooltip != nullptr && !isOverOverlay)
			{
				ImGui::SetTooltip("%s", painter.m_ClippedTextTooltip);
			}
			else if (canvasState.m_HoveredSocket != INVALID_INDEX)
			{
				const SocketRow& socket = graphView.m_Sockets[canvasState.m_HoveredSocket];
				ImGui::BeginTooltip();
				ImGui::PushStyleColor(ImGuiCol_Text, SocketColor(socket.m_Type));
				ImGui::TextUnformatted(SocketTypeName(socket.m_Type));
				ImGui::PopStyleColor();
				ImGui::SameLine();
				ImGui::TextDisabled("%s", socket.m_Name);
				ImGui::TextDisabled
				(
					"%s",
					socket.m_Shape == SocketShape::CIRCLE       ? "uniform value"
						: socket.m_Shape == SocketShape::SQUARE ? "resource handle"
																: "varying per pixel"
				);

				if (canvasState.m_IsSocketLinked[canvasState.m_HoveredSocket])
				{
					ImGui::TextDisabled("Alt click removes its links.");
				}

				ImGui::EndTooltip();
			}
			else if (canvasState.m_HoveredValueSocket != INVALID_INDEX)
			{
				const SocketType type =
					graphView.m_Sockets[canvasState.m_HoveredValueSocket].m_Type;
				ImGui::SetTooltip("%s", ValueFieldTooltip(type));
			}
			else if (canvasState.m_HoveredLink != INVALID_INDEX)
			{
				const LinkRow& link = graphView.m_Links[canvasState.m_HoveredLink];
				ImGui::BeginTooltip();
				ImGui::Text
				(
					"%s -> %s",
					SocketTypeName(graphView.m_Sockets[link.m_FromSocket].m_Type),
					SocketTypeName(graphView.m_Sockets[link.m_ToSocket].m_Type)
				);

				ImGui::TextDisabled
				(
					"%s -> %s",
					graphView.m_Nodes[canvasState.m_SocketOwnerNodes[link.m_FromSocket]].m_Title,
					graphView.m_Nodes[canvasState.m_SocketOwnerNodes[link.m_ToSocket]].m_Title
				);

				ImGui::TextDisabled
				(
					"Click selects it; Delete or X then removes it. Alt click removes it at once."
				);

				ImGui::EndTooltip();
			}
			else if (isOverZoomIn)
			{
				ImGui::SetTooltip
				(
					"Zoom in on the centre by three wheel steps (zoom range 10 to 250 percent)."
				);
			}
			else if (isOverZoomOut)
			{
				ImGui::SetTooltip
				(
					"Zoom out from the centre by three wheel steps (zoom range 10 to 250 percent)."
				);
			}
			else if (isOverFitButton)
			{
				ImGui::SetTooltip
				(
					"Fit all: show every node and frame, at 100 percent zoom at most (Home)."
				);
			}
			else if (isOverMinimap)
			{
				ImGui::SetTooltip
				(
					"Map of the graph; the box is the visible part. Click or drag to move the view there."
				);
			}
		}

		DrawValuePopup(canvasState, graphView, events);
		canvasState.m_Stats.m_CpuMilliseconds =
			static_cast<f32>(profile::CurrentTimeMicroseconds() - startMicroseconds) * 0.001f;
	}
} // namespace ui
