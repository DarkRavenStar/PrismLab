// Source/UI/CanvasText.cpp
// Text of the node canvas: the members of Painter that shorten, queue and flush text, and that end a text or GPU batch
// where a later shape covers it. The glyph quads themselves come from UI/MSDFCanvasText.h.

#include <algorithm>
#include <cfloat>
#include <cstring>

#include "imgui.h"

#include "UI/Canvas.h"
#include "UI/CanvasParts.h"
#include "UI/MSDFCanvasText.h"
#include "UI/RectOverlapGrid.h"

namespace
{
	constexpr char ELLIPSIS[] = "...";
} // namespace

namespace ui
{
	u32 Painter::AddGPUCommand(const ui::CanvasGPUCommand& command) const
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

	void Painter::CloseGPUBatch() const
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

	void Painter::FlushText() const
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

	void Painter::StrikeThrough(ImVec2 from, ImVec2 to, u32 color) const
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

	void Painter::BeginTextOccluder(ImVec2 a, ImVec2 b) const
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

	void Painter::EndTextOwner(ImVec2 a, ImVec2 b) const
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

	void Painter::DrawText(ImFont* font, f32 worldSize, ImVec2 position, u32 color, const char* text, const ImVec4* clip) const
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

	void Painter::DrawClippedText
	(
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

		if (isHovered &&
			m_MousePosition.x >= position.x &&
			m_MousePosition.x < clip.z &&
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
} // namespace ui
