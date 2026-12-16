// Source/UI/FreeTypeFont.cpp
// Glyph outlines and metrics from FreeType 2.14.3 (ThirdParty/freetype) for the MSDF atlas.
// Outlines are loaded unscaled and unhinted (FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING), so every coordinate is in font units and the
// result does not depend on a pixel size; dividing by units_per_EM gives em. FT_Outline_Decompose walks lines, conic (quadratic)
// and cubic segments, each contour closed back to its start, into msdfgen contours.
#include <algorithm>
#include <cstddef>

#include "ft2build.h"

#include "Core/LibraryAllocators.h"
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_MODULE_H
#include FT_BBOX_H

#include "FontLoaders.h"

namespace
{
	// FT_Memory callbacks onto one core::Allocator. FreeType frees without a size, so the blocks carry their own (AllocateUnsized).
	core::Allocator& AllocatorOf(FT_Memory memory)
	{
		return *static_cast<core::Allocator*>(memory->user);
	}

	void* AllocateBlock(FT_Memory memory, long size)
	{
		return core::AllocateUnsized(AllocatorOf(memory), static_cast<u64>(size));
	}

	void FreeBlock(FT_Memory memory, void* block)
	{
		core::FreeUnsized(AllocatorOf(memory), block);
	}

	void* ReallocateBlock(FT_Memory memory, long currentSize, long newSize, void* block)
	{
		MARK_UNUSED(currentSize);

		return core::ReallocateUnsized(AllocatorOf(memory), block, static_cast<u64>(newSize));
	}

	struct ShapeBuilder
	{
		msdfgen::Shape* m_Shape = nullptr;
		msdfgen::Contour* m_Contour = nullptr;
		msdfgen::Point2 m_Position;
		f64 m_EmScale = 1.0;
	};

	msdfgen::Point2 ToPoint(const FT_Vector* vector, f64 emScale)
	{
		return msdfgen::Point2
		(
			static_cast<double>(vector->x) * emScale,
			static_cast<double>(vector->y) * emScale
		);
	}

	int MoveTo(const FT_Vector* to, void* user)
	{
		ShapeBuilder& builder = *static_cast<ShapeBuilder*>(user);
		builder.m_Contour = &builder.m_Shape->addContour();
		builder.m_Position = ToPoint(to, builder.m_EmScale);

		return 0;
	}

	int LineTo(const FT_Vector* to, void* user)
	{
		ShapeBuilder& builder = *static_cast<ShapeBuilder*>(user);
		const msdfgen::Point2 target = ToPoint(to, builder.m_EmScale);

		if (builder.m_Contour != nullptr && !(target == builder.m_Position))
		{
			builder.m_Contour->addEdge(msdfgen::EdgeHolder(builder.m_Position, target));
		}

		builder.m_Position = target;

		return 0;
	}

	int ConicTo(const FT_Vector* control, const FT_Vector* to, void* user)
	{
		ShapeBuilder& builder = *static_cast<ShapeBuilder*>(user);
		const msdfgen::Point2 target = ToPoint(to, builder.m_EmScale);

		if (builder.m_Contour != nullptr)
		{
			builder.m_Contour->addEdge
			(
				msdfgen::EdgeHolder(builder.m_Position, ToPoint(control, builder.m_EmScale), target)
			);
		}

		builder.m_Position = target;

		return 0;
	}

	int CubicTo(
		const FT_Vector* control1,
		const FT_Vector* control2,
		const FT_Vector* to,
		void* user
	)
	{
		ShapeBuilder& builder = *static_cast<ShapeBuilder*>(user);
		const msdfgen::Point2 target = ToPoint(to, builder.m_EmScale);

		if (builder.m_Contour != nullptr)
		{
			builder.m_Contour->addEdge(msdfgen::EdgeHolder
			(
				builder.m_Position,
				ToPoint(control1, builder.m_EmScale),
				ToPoint(control2, builder.m_EmScale),
				target
			));
		}

		builder.m_Position = target;

		return 0;
	}
} // namespace

namespace ui
{
	// Loads the glyph of `codepoint` into a new work entry of `font`; skips codepoints the font lacks.
	static void LoadGlyphWork(FT_Face face, f32 emScale, u32 codepoint, LoadedFont& font)
	{
		const FT_UInt glyphIndex = FT_Get_Char_Index(face, codepoint);

		if (glyphIndex == 0 ||
			FT_Load_Glyph
			(
				face,
				glyphIndex,
				FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP
			) != 0)
		{
			return; // not in the font
		}

		GlyphWork& work = font.m_Works.emplace_back();
		work.m_Record.m_Codepoint = codepoint;
		work.m_Record.m_AdvanceEm = static_cast<f32>(face->glyph->metrics.horiAdvance) * emScale;
		FT_Outline& outline = face->glyph->outline;

		if (face->glyph->format != FT_GLYPH_FORMAT_OUTLINE || outline.n_points == 0)
		{
			return; // a space: advance only
		}

		FT_BBox box = {};
		// exact bounds of the curves, not of their control points
		FT_Outline_Get_BBox(&outline, &box);

		if (box.xMax <= box.xMin || box.yMax <= box.yMin)
		{
			return;
		}

		ShapeBuilder builder;
		builder.m_Shape = &work.m_Shape;
		builder.m_EmScale = emScale;
		FT_Outline_Funcs functions = {};
		functions.move_to = MoveTo;
		functions.line_to = LineTo;
		functions.conic_to = ConicTo;
		functions.cubic_to = CubicTo;

		if (FT_Outline_Decompose(&outline, &functions, &builder) != 0)
		{
			work.m_Shape = msdfgen::Shape();

			return;
		}

		work.m_HasOutline = !work.m_Shape.contours.empty();
		work.m_BoxLeftEm = static_cast<f32>(box.xMin) * emScale;
		work.m_BoxBottomEm = static_cast<f32>(box.yMin) * emScale;
		work.m_BoxWidthEm = static_cast<f32>(box.xMax - box.xMin) * emScale;
		work.m_BoxHeightEm = static_cast<f32>(box.yMax - box.yMin) * emScale;
	}

	bool LoadFontWithFreeType(
		const void* fontData,
		size_t fontSize,
		const FontSettings& settings,
		core::Allocator allocator,
		LoadedFont& font
	)
	{
		FT_MemoryRec_ memory = {};
		memory.user = &allocator;
		memory.alloc = AllocateBlock;
		memory.free = FreeBlock;
		memory.realloc = ReallocateBlock;
		FT_Library library = nullptr;

		if (FT_New_Library(&memory, &library) != 0)
		{
			return false;
		}

		FT_Add_Default_Modules(library);
		FT_Face face = nullptr;

		const bool isFaceCreated = FT_New_Memory_Face
								   (
									   library,
									   static_cast<const FT_Byte*>(fontData),
									   static_cast<FT_Long>(fontSize),
									   0,
									   &face
								   ) == 0;
		bool isFaceUsable = isFaceCreated && face->units_per_EM != 0;

		if (isFaceUsable)
		{
			isFaceUsable = FT_IS_SCALABLE(face);
		}

		if (!isFaceUsable)
		{
			if (face != nullptr)
			{
				FT_Done_Face(face);
			}

			FT_Done_Library(library);

			return false;
		}

		const f32 emScale = 1.0f / static_cast<f32>(face->units_per_EM);
		font.m_AscentEm = static_cast<f32>(face->ascender) * emScale;
		font.m_DescentEm = static_cast<f32>(face->descender) * emScale;
		// the line height is ascender - descender + gap
		const long lineGap = face->height - (face->ascender - face->descender);
		font.m_LineGapEm = static_cast<f32>(lineGap > 0 ? lineGap : 0) * emScale;

		const u32 rangeBegin = settings.m_ExtraFirstCodepoint != 0
			? std::min(settings.m_FirstCodepoint, settings.m_ExtraFirstCodepoint)
			: settings.m_FirstCodepoint; // the extra range may lie below the first one
		const u32 rangeEnd = std::max(settings.m_LastCodepoint, settings.m_ExtraLastCodepoint);

		for (u32 codepoint = rangeBegin; codepoint <= rangeEnd; ++codepoint)
		{
			if (CodepointInRanges(codepoint, settings))
			{
				LoadGlyphWork(face, emScale, codepoint, font);
			}
		}

		FT_Done_Face(face);
		FT_Done_Library(library);

		return true;
	}
} // namespace ui
