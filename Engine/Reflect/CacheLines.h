// Engine/Reflect/CacheLines.h
// How the rows of a reflected struct use cache lines, computed from its type table: no instance is needed and nothing is
// measured. The rows are taken to lie back to back in one array that starts on a line boundary, which is how a
// data-oriented table holds them. Paradigm: DOD (plain result structs, free functions, no state).
//
// Usage:
//   const reflect::CacheLineUse use = reflect::AnalyzeCacheLines(*reflect::TypeOf<Row>(registry), 64);
//   std::string text = reflect::CacheLineReport(registry, "render::", 64);
// CALLED BY: prismlab_cli --cache-lines (Source/Cli/main.cpp) and the reflection tests.
#pragma once

#include <string>
#include <string_view>

#include "Core/BasicTypes.h"

namespace reflect
{
	struct Registry;
	struct TypeInfo;
	struct FieldInfo;

	constexpr u32 DEFAULT_CACHE_LINE_BYTES = 64;
	constexpr std::string_view CACHE_LINE_ALL_TYPES = "all"; // CacheLineReport filter: every struct, no field lines

	struct CacheLineUse
	{
		u32 m_RowBytes = 0; // sizeof the struct
		u32 m_LinesPerRow = 0; // the fewest lines one row can occupy
		// The row positions repeat after m_PeriodRows rows; m_StraddlingRows of those touch one line more than m_LinesPerRow.
		u32 m_PeriodRows = 0;
		u32 m_StraddlingRows = 0;
		u32 m_ReflectedBytes = 0; // the sum of the reflected members
		u32 m_OtherBytes = 0; // the rest: padding and members that are not reflected
	};

	// Bytes the member takes inside the struct (for a std::vector the vector object, not its elements).
	u32 FieldBytes(const FieldInfo& field);

	// `type` is a reflected struct of a non-zero size and `lineBytes` is not zero; otherwise every number is zero.
	CacheLineUse AnalyzeCacheLines(const TypeInfo& type, u32 lineBytes);

	// A text table of every reflected struct whose qualified name contains `filter`, sorted by name. With a filter other than
	// CACHE_LINE_ALL_TYPES each struct is followed by its fields; a std::vector or array field also says how many of its
	// elements fit one line (the column view of a struct-of-arrays table). Empty when no struct matches or `lineBytes` is 0.
	std::string CacheLineReport(const Registry& registry, std::string_view filter, u32 lineBytes);
} // namespace reflect
