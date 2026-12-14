// Source/UI/MSDFCanvasText.cpp
// Dear ImGui adapter of the MSDF text: see UI/MSDFCanvasText.h.
#include "UI/MSDFCanvasText.h"

#include <algorithm>

namespace
{
	using ui::INDICES_PER_GLYPH;
	using ui::MsdfAtlas;
	using ui::MsdfTextBackend;
	using ui::PixelsPerEmForLineHeight;
	using ui::StyleReachEm;
	using ui::TextVertex;
	using ui::VERTICES_PER_GLYPH;

	// Glyphs per PrimReserve. With 16-bit indices a reserve stays under the 65,536 vertices that one draw can address (at 4
	// vertices each), so ImDrawList moves to a new vertex offset (a new draw command) only between reserves. With 32-bit
	// indices (ThirdParty/imgui_user_config.h) nothing splits, and a whole layer's text is one reserve.
	constexpr size_t MAX_GLYPHS_PER_RESERVE =
		sizeof(ImDrawIdx) >= 4 ? static_cast<size_t>(1) << 24 : 8192;

	// True when text of `a` and `b` can share one begin callback, texture bind and draw: the backends point at the same
	// texture, callbacks and host (the editor packs all its fonts into one sheet, so they do).
	bool SharesDrawState(const MsdfTextBackend& a, const MsdfTextBackend& b)
	{
		return &a == &b ||
			(a.m_AtlasTexture == b.m_AtlasTexture && a.m_BeginCallback == b.m_BeginCallback &&
			 a.m_EndCallback == b.m_EndCallback && a.m_HostData == b.m_HostData);
	}

	// Cuts an axis-aligned glyph quad (vertices 0 top-left, 2 bottom-right) at a clip rectangle into `out` (which may be
	// `quad` itself). Returns false when nothing is left.
	bool ClipQuad(const TextVertex* quad, const ImVec4& clip, TextVertex* out)
	{
		const f32 left = std::max(quad[0].x, clip.x);
		const f32 right = std::min(quad[2].x, clip.z);
		const f32 top = std::max(quad[0].y, clip.y);
		const f32 bottom = std::min(quad[2].y, clip.w);

		if (left >= right || top >= bottom)
		{
			return false;
		}

		const f32 width = quad[2].x - quad[0].x;
		const f32 height = quad[2].y - quad[0].y;
		const f32 u0 = quad[0].m_U + (quad[2].m_U - quad[0].m_U) * (left - quad[0].x) / width;
		const f32 u1 = quad[0].m_U + (quad[2].m_U - quad[0].m_U) * (right - quad[0].x) / width;
		const f32 v0 = quad[0].m_V + (quad[2].m_V - quad[0].m_V) * (top - quad[0].y) / height;
		const f32 v1 = quad[0].m_V + (quad[2].m_V - quad[0].m_V) * (bottom - quad[0].y) / height;
		const u32 color = quad[0].m_Color;
		out[0] = TextVertex{
			.x = left,
			.y = top,
			.m_U = u0,
			.m_V = v0,
			.m_Color = color,
		};

		out[1] = TextVertex{
			.x = right,
			.y = top,
			.m_U = u1,
			.m_V = v0,
			.m_Color = color,
		};

		out[2] = TextVertex{
			.x = right,
			.y = bottom,
			.m_U = u1,
			.m_V = v1,
			.m_Color = color,
		};

		out[3] = TextVertex{
			.x = left,
			.y = bottom,
			.m_U = u0,
			.m_V = v1,
			.m_Color = color,
		};

		return true;
	}

	// Lays `text` out into backend.m_Scratch with its top-left at `position`; false when there is nothing to draw.
	bool LayOutText(
		const MsdfTextBackend& backend,
		f32 lineHeight,
		ImVec2 position,
		u32 color,
		const char* text
	)
	{
		std::vector<TextVertex>& quads = backend.m_Scratch;
		quads.clear();

		if (text == nullptr || *text == '\0' || (color >> 24) == 0)
		{
			return false;
		}

		const MsdfAtlas& atlas = *backend.m_Atlas;
		const f32 pixelsPerEm = PixelsPerEmForLineHeight(atlas, lineHeight);
		const f32 baseline = position.y + atlas.m_AscentEm * pixelsPerEm;
		AppendTextQuads
		(
			atlas,
			text,
			pixelsPerEm,
			position.x,
			baseline,
			color,
			StyleReachEm(ClampTextStyle(atlas, backend.m_Style)),
			quads
		);

		return !quads.empty();
	}

	// Copies the quads of `source` to `destination` (which may be `source`: it then compacts in place), cut at `clip`
	// (null: uncut); glyphs entirely outside are dropped. Returns the vertices written.
	size_t CopyClippedQuads(
		const TextVertex* source,
		size_t vertexCount,
		const ImVec4* clip,
		TextVertex* destination
	)
	{
		size_t written = 0;

		for (size_t first = 0; first + VERTICES_PER_GLYPH <= vertexCount;
			 first += VERTICES_PER_GLYPH)
		{
			if (clip == nullptr)
			{
				for (u32 i = 0; i < VERTICES_PER_GLYPH; ++i)
				{
					destination[written + i] = source[first + i];
				}

				written += VERTICES_PER_GLYPH;
			}
			else if (ClipQuad(&source[first], *clip, &destination[written]))
			{
				written += VERTICES_PER_GLYPH;
			}
		}

		return written;
	}

	// Adds the quads to the draw list's current command (current texture and callback state).
	void WriteQuads(ImDrawList* drawList, const TextVertex* vertices, size_t vertexCount)
	{
		size_t first = 0;

		while (first + VERTICES_PER_GLYPH <= vertexCount)
		{
			const size_t glyphCount =
				std::min((vertexCount - first) / VERTICES_PER_GLYPH, MAX_GLYPHS_PER_RESERVE);

			drawList->PrimReserve
			(
				static_cast<int>(glyphCount * INDICES_PER_GLYPH),
				static_cast<int>(glyphCount * VERTICES_PER_GLYPH)
			);

			for (size_t glyph = 0; glyph < glyphCount; ++glyph)
			{
				const TextVertex* quad = &vertices[first + glyph * VERTICES_PER_GLYPH];
				drawList->PrimQuadUV
				(
					ImVec2(quad[0].x, quad[0].y),
					ImVec2(quad[1].x, quad[1].y),
					ImVec2(quad[2].x, quad[2].y),
					ImVec2(quad[3].x, quad[3].y),
					ImVec2(quad[0].m_U, quad[0].m_V),
					ImVec2(quad[1].m_U, quad[1].m_V),
					ImVec2(quad[2].m_U, quad[2].m_V),
					ImVec2(quad[3].m_U, quad[3].m_V),
					quad[0].m_Color
				);
			}

			first += glyphCount * VERTICES_PER_GLYPH;
		}
	}
} // namespace

namespace ui
{
	bool IsMSDFTextBatchEmpty(const MSDFTextBatch& batch)
	{
		for (u32 font = 0; font < batch.m_FontCount; ++font)
		{
			if (!batch.m_Vertices[font].empty())
			{
				return false;
			}
		}

		return true;
	}

	f32 PixelsPerEmForLineHeight(const MsdfAtlas& atlas, f32 lineHeight)
	{
		const f32 heightEm = atlas.m_AscentEm - atlas.m_DescentEm;

		return heightEm > 0.0f ? lineHeight / heightEm : lineHeight;
	}

	f32 MsdfTextWidth(const MsdfTextBackend& backend, f32 lineHeight, const char* text)
	{
		return MeasureTextWidth
		(
			*backend.m_Atlas,
			text,
			PixelsPerEmForLineHeight(*backend.m_Atlas, lineHeight)
		);
	}

	void AddMsdfText(
		ImDrawList* drawList,
		const MsdfTextBackend& backend,
		f32 lineHeight,
		ImVec2 position,
		u32 color,
		const char* text,
		const ImVec4* clip
	)
	{
		if (!LayOutText(backend, lineHeight, position, color, text))
		{
			return;
		}

		std::vector<TextVertex>& quads = backend.m_Scratch;
		const size_t vertexCount = CopyClippedQuads(quads.data(), quads.size(), clip, quads.data());

		if (vertexCount == 0)
		{
			return;
		}

		drawList->AddCallback(backend.m_BeginCallback, const_cast<MsdfTextBackend*>(&backend));
		drawList->PushTexture(ImTextureRef(backend.m_AtlasTexture));
		WriteQuads(drawList, quads.data(), vertexCount);
		drawList->PopTexture();
		drawList->AddCallback(backend.m_EndCallback, const_cast<MsdfTextBackend*>(&backend));
	}

	bool QueueMSDFText(
		MSDFTextBatch& batch,
		const MsdfTextBackend& backend,
		f32 lineHeight,
		ImVec2 position,
		u32 color,
		const char* text,
		const ImVec4* clip
	)
	{
		u32 font = 0;

		while (font < batch.m_FontCount && !SharesDrawState(*batch.m_Backends[font], backend))
		{
			++font;
		}

		if (font == batch.m_FontCount)
		{
			if (batch.m_FontCount == MSDF_TEXT_BATCH_MAX_FONTS)
			{
				return false;
			}

			batch.m_Backends[font] = &backend;
			batch.m_Vertices[font].clear();
			++batch.m_FontCount;
		}

		if (!LayOutText(backend, lineHeight, position, color, text))
		{
			return true;
		}

		const std::vector<TextVertex>& quads = backend.m_Scratch;
		std::vector<TextVertex>& run = batch.m_Vertices[font];
		const size_t firstVertex = run.size();
		run.resize(firstVertex + quads.size());
		const size_t written =
			CopyClippedQuads(quads.data(), quads.size(), clip, run.data() + firstVertex);

		run.resize(firstVertex + written);

		return true;
	}

	u32 FlushMSDFTextBatch(MSDFTextBatch& batch, ImDrawList* drawList)
	{
		u32 glyphCount = 0;
		const MsdfTextBackend* lastBackend = nullptr;

		// One begin callback per font switches the shader and its uniforms; the next font's begin replaces that state, so
		// only the last font needs the end callback back to the default shader.
		for (u32 font = 0; font < batch.m_FontCount; ++font)
		{
			std::vector<TextVertex>& run = batch.m_Vertices[font];

			if (run.empty())
			{
				continue;
			}

			const MsdfTextBackend* backend = batch.m_Backends[font];
			drawList->AddCallback(backend->m_BeginCallback, const_cast<MsdfTextBackend*>(backend));
			drawList->PushTexture(ImTextureRef(backend->m_AtlasTexture));
			WriteQuads(drawList, run.data(), run.size());
			drawList->PopTexture();
			glyphCount += static_cast<u32>(run.size() / VERTICES_PER_GLYPH);
			run.clear();
			lastBackend = backend;
		}

		if (lastBackend != nullptr)
		{
			drawList->AddCallback
			(
				lastBackend->m_EndCallback,
				const_cast<MsdfTextBackend*>(lastBackend)
			);
		}

		for (u32 font = 0; font < batch.m_FontCount; ++font)
		{
			batch.m_Backends[font] = nullptr;
		}

		batch.m_FontCount = 0;

		return glyphCount;
	}
} // namespace ui
