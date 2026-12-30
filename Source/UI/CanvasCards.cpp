// Source/UI/CanvasCards.cpp
// Drawing of the node cards: body, header, title, sockets, value fields, preview, the simplified card at low zoom and
// the reroutes.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "imgui.h"

#include "Core/Assert.h"
#include "Profile/Profile.h"
#include "UI/Canvas.h"
#include "UI/CanvasGPUBuild.h"
#include "UI/CanvasParts.h"
#include "UI/Theme.h"

namespace
{
	constexpr f32 PI = 3.14159265f;
	constexpr f32 TITLE_FONT_SIZE = 15.0f;
	constexpr f32 LABEL_FONT_SIZE = 14.0f;
	constexpr f32 VALUE_FONT_SIZE = 12.5f;
	constexpr f32 BADGE_FONT_SIZE = 10.0f;
	// World units a card's drawing reaches past its rectangle (glow 6, shadow 8, a glowing socket's ring 9.5); also the margin
	// of the visibility test.
	constexpr f32 CARD_DRAW_REACH = 12.0f;
	// A zoomed-out title (CANVAS_ZOOMED_OUT_TITLE_PIXELS): pixels kept free at the card's sides, line pitch in font sizes,
	// and the most lines it wraps over.
	constexpr f32 ZOOMED_OUT_TITLE_PADDING = 2.0f;
	constexpr f32 ZOOMED_OUT_TITLE_LINE_SPACING = 1.1f;
	constexpr u32 ZOOMED_OUT_TITLE_MAX_LINES = 4;

	void DrawSocketShape
	(
		const ui::Painter& painter,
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
	void DrawColorValueField(const ui::Painter& painter, ImVec2 topLeft, ImVec2 bottomRight, const ui::SocketRow& socket)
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
	void DrawBoolValueField(const ui::Painter& painter, ImVec2 topLeft, ImVec2 bottomRight, const ui::SocketRow& socket)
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
				centerY - ui::FontPixelSize(VALUE_FONT_SIZE, painter.m_Zoom) * 0.5f
			),
			ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
			isOn ? "On" : "Off"
		);
	}

	// The component's name at the left, its value at the right.
	void DrawVectorValueField
	(
		const ui::Painter& painter,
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
		const f32 textTop = (topLeft.y + bottomRight.y) * 0.5f - ui::FontPixelSize(VALUE_FONT_SIZE, painter.m_Zoom) * 0.5f;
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
	void DrawNumberValueField
	(
		const ui::Painter& painter,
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
				(topLeft.y + bottomRight.y) * 0.5f - ui::FontPixelSize(VALUE_FONT_SIZE, painter.m_Zoom) * 0.5f
			),
			ui::ThemeColor(ui::ColorRole::TEXT),
			text
		);
	}

	// One inline value field of an unlinked input (`component` picks the field of a vector); highlighted while hovered or
	// edited.
	void DrawValueField
	(
		const ui::Painter& painter,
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
	void DrawPreviewPixels(const ui::Painter& painter, ImVec2 ia, ImVec2 ib, const ui::NodeRow& node)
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
	void DrawPreviewSphere(const ui::Painter& painter, ImVec2 ia, ImVec2 ib, u32 baseColor)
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
	void DrawPreviewNoise(const ui::Painter& painter, ImVec2 ia, ImVec2 ib, u32 baseColor, u32 seed)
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
	void DrawPreview(const ui::Painter& painter, ImVec2 a, ImVec2 b, const ui::NodeRow& node, u32 seed)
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
	CardLayout MakeCardLayout(const ui::Painter& painter, u32 nodeIndex)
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
	void DrawCardShadow(const ui::Painter& painter, const CardLayout& card)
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
	void DrawCardGlow(const ui::Painter& painter, const CardLayout& card)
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
	void DrawCardBody(const ui::Painter& painter, const CardLayout& card, const ui::NodeRow& node, const CardOutline& outline)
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
			isBypassed
				? ui::ThemeColor(ui::ColorRole::NODE_BODY_DISABLED)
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
	void DrawCardChevron(const ui::Painter& painter, const CardLayout& card)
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
	f32 DrawCardBadge(const ui::Painter& painter, const CardLayout& card, const ui::NodeRow& node)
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
					cy - ui::FontPixelSize(BADGE_FONT_SIZE, painter.m_Zoom) * 0.5f - 0.5f
				),
				ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT), 220),
				node.m_Badge
			);

			titleRight = badgeTopLeft.x - painter.ToScreenLength(6.0f);
		}

		return titleRight;
	}

	// The error mark or the compiling spinner left of the badge; returns the new right edge for the title.
	f32 DrawCardStatusIcon(const ui::Painter& painter, const CardLayout& card, const ui::NodeRow& node, f32 titleRight)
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
				ImVec2(c.x - tw * 0.5f, c.y - ui::FontPixelSize(12.0f, painter.m_Zoom) * 0.5f - 0.5f),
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
		const ui::Painter* m_Painter = nullptr;
		f32 m_WorldSize = 0.0f;
	};

	f32 MeasureTitleBytes(const void* context, const char* text, size_t bytes)
	{
		const TitleMeasure& measure = *static_cast<const TitleMeasure*>(context);
		char buffer[ui::MAX_SHORTENED_TEXT_BYTES + 1];
		// a cut at the buffer size must not end inside a multibyte character: the prefix is found on the source, where the
		// byte after the cut is still there
		const size_t count = ui::UTF8PrefixLength(text, std::min(bytes, ui::MAX_SHORTENED_TEXT_BYTES));
		std::memcpy(buffer, text, count);
		buffer[count] = '\0';

		return measure.m_Painter->TextWidth(measure.m_Painter->m_Fonts->m_Bold, measure.m_WorldSize, buffer);
	}

	// A title too small to read at this zoom: drawn at CANVAS_ZOOMED_OUT_TITLE_PIXELS instead, word-wrapped over the whole card
	// (centred on it) and its last line shortened with an ellipsis. A card lower than one line shows no title; hovering a
	// shortened title shows it whole.
	void DrawZoomedOutTitle(const ui::Painter& painter, const CardLayout& card, const ui::NodeRow& node)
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
			card.m_IsBypassed
				? ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT), 150)
				: ui::ThemeColor(ui::ColorRole::TEXT);

		const f32 blockHeight = pixels + lineHeight * static_cast<f32>(lineCount - 1);
		f32 y = (clip.y + clip.w - blockHeight) * 0.5f;
		char line[ui::MAX_SHORTENED_TEXT_BYTES + 1];

		for (u32 i = 0; i < lineCount; ++i)
		{
			// a line over the buffer size is cut on a character boundary, found on the title itself
			const char* lineStart = node.m_Title + lines[i].m_Begin;
			const size_t lineBytes = std::min<size_t>(lines[i].m_End - lines[i].m_Begin, ui::MAX_SHORTENED_TEXT_BYTES);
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
	void DrawCardTitle(const ui::Painter& painter, const CardLayout& card, const ui::NodeRow& node, f32 titleRight)
	{
		if (ui::FontPixelSize(TITLE_FONT_SIZE, painter.m_Zoom) < ui::CANVAS_LOD_MIN_READABLE_PIXELS)
		{
			DrawZoomedOutTitle(painter, card, node);

			return;
		}

		const ImVec2 a = card.m_A;
		const f32 cy = card.m_CenterY;
		const bool isBypassed = card.m_IsBypassed;
		const ImVec4 clip(a.x, a.y, titleRight, a.y + card.m_HeaderHeight);
		const f32 titleY = cy - ui::FontPixelSize(TITLE_FONT_SIZE, painter.m_Zoom) * 0.5f - 0.5f;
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
	SocketLinkHighlight ClassifySocketForDraggedLink(const ui::Painter& painter, u32 socketIndex)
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
	void DrawInputSocketRow
	(
		const ui::Painter& painter,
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
	void DrawCardSocketRow
	(
		const ui::Painter& painter,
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

		const f32 labelY = socketScreenPosition.y - ui::FontPixelSize(LABEL_FONT_SIZE, painter.m_Zoom) * 0.5f - 0.5f;
		const u32 labelColor =
			isDimmed
				? ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), 100)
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
				ImVec2(labelPosition.x + tw, labelPosition.y + ui::FontPixelSize(LABEL_FONT_SIZE, painter.m_Zoom))
			);
		}
		else
		{
			DrawInputSocketRow(painter, card, socket, socketIndex, socketScreenPosition, labelY, labelColor, isDimmed);
		}
	}

	// Rows: outputs first, then inputs.
	void DrawCardSocketRows(const ui::Painter& painter, const CardLayout& card, const ui::NodeRow& node)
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
	void DrawCardPreview(const ui::Painter& painter, const CardLayout& card, const ui::NodeRow& node, u32 nodeIndex)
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
	void DrawLowZoomCard
	(
		const ui::Painter& painter,
		const CardLayout& card,
		const ui::NodeRow& node,
		const CardOutline& outline
	)
	{
		static_assert(ui::SOCKET_RADIUS * 2.0f * ui::CANVAS_LOD_LOW_ZOOM < ui::CANVAS_LOD_MIN_READABLE_PIXELS);
		const ImVec2 a = card.m_A;
		const ImVec2 b = card.m_B;
		const f32 headerBottom = card.m_IsCollapsed ? b.y : std::min(a.y + card.m_HeaderHeight, b.y);

		painter.m_DrawList->AddRectFilled
		(
			a,
			b,
			card.m_IsBypassed
				? ui::ThemeColor(ui::ColorRole::NODE_BODY_DISABLED)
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
	void DrawLowZoomDropTargets(const ui::Painter& painter, const CardLayout& card, const ui::NodeRow& node)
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
	void DrawLowZoomCardContents
	(
		const ui::Painter& painter,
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

	void DrawCard(const ui::Painter& painter, u32 nodeIndex)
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

	void DrawReroute(const ui::Painter& painter, u32 index)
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
} // namespace

namespace ui
{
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
} // namespace ui
