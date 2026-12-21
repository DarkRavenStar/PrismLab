// Source/Reflect/CacheLines.cpp

#include "Reflect/CacheLines.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <vector>

#include "Reflect/Registry.h"

namespace
{
	constexpr u32 LINE_TEXT_BYTES = 512; // one line of the report; longer type names are cut

	void AppendLine(std::string& out, const char* format, ...)
	{
		char text[LINE_TEXT_BYTES];
		va_list arguments;
		va_start(arguments, format);
		std::vsnprintf(text, sizeof(text), format, arguments);
		va_end(arguments);
		out += text;
		out += '\n';
	}

	void AppendFields(std::string& out, const reflect::TypeInfo& type, u32 lineBytes)
	{
		for (const reflect::FieldInfo& field : reflect::Fields(type))
		{
			const u32 bytes = reflect::FieldBytes(field);
			// The lines the member touches in a row that starts on a line boundary.
			const u32 firstLine = field.m_Offset / lineBytes;
			const u32 lastLine = (field.m_Offset + std::max(bytes, 1u) - 1) / lineBytes;
			AppendLine
			(
				out,
				"    %-32s offset %5u B  size %5u B  lines %u-%u",
				field.m_Name,
				field.m_Offset,
				bytes,
				firstLine,
				lastLine
			);

			if (field.m_Container != reflect::ContainerType::NONE && field.m_ElementSize != 0)
			{
				AppendLine
				(
					out,
					"    %-32s element %u B, %.2f elements per line",
					"",
					field.m_ElementSize,
					static_cast<double>(lineBytes) / static_cast<double>(field.m_ElementSize)
				);
			}
		}
	}
}  // namespace

namespace reflect
{
	u32 FieldBytes(const FieldInfo& field)
	{
		switch (field.m_Container)
		{
			case ContainerType::ARRAY: return field.m_ElementSize * field.m_Count;
			case ContainerType::VECTOR:
				// the same for every element type but bool
				return static_cast<u32>(sizeof(std::vector<u8>));
			case ContainerType::NONE: break;
		}

		return field.m_ElementSize;
	}

	CacheLineUse AnalyzeCacheLines(const TypeInfo& type, u32 lineBytes)
	{
		CacheLineUse use;

		if (type.m_Type != TypeCode::STRUCT || type.m_Size == 0 || lineBytes == 0)
		{
			return use;
		}

		use.m_RowBytes = type.m_Size;
		use.m_LinesPerRow = (type.m_Size - 1) / lineBytes + 1;
		use.m_PeriodRows = lineBytes / std::gcd(type.m_Size, lineBytes);

		for (u32 row = 0; row < use.m_PeriodRows; ++row)
		{
			const u64 start = static_cast<u64>(row) * type.m_Size;
			const u64 lines = (start + type.m_Size - 1) / lineBytes - start / lineBytes + 1;
			use.m_StraddlingRows += lines > use.m_LinesPerRow ? 1 : 0;
		}

		for (const FieldInfo& field : Fields(type))
		{
			use.m_ReflectedBytes += FieldBytes(field);
		}

		use.m_OtherBytes = type.m_Size > use.m_ReflectedBytes ? type.m_Size - use.m_ReflectedBytes : 0;

		return use;
	}

	std::string CacheLineReport(const Registry& registry, std::string_view filter, u32 lineBytes)
	{
		if (lineBytes == 0)
		{
			return {};
		}

		const bool isEveryType = filter == CACHE_LINE_ALL_TYPES;
		std::vector<const TypeInfo*> types;

		for (const TypeInfo* type : registry.m_Types)
		{
			bool isNamed = isEveryType;

			if (!isNamed)
			{
				isNamed = std::string_view(type->m_Name).find(filter) != std::string_view::npos;
			}

			if (type->m_Type == TypeCode::STRUCT && type->m_Size != 0 && isNamed)
			{
				types.push_back(type);
			}
		}

		if (types.empty())
		{
			return {};
		}

		std::sort
		(
			types.begin(),
			types.end(),
			[](const TypeInfo* left, const TypeInfo* right)
			{
				return std::strcmp(left->m_Name, right->m_Name) < 0;
			}
		);

		std::string out;
		AppendLine(out, "cache lines of %u B; rows back to back in an array that starts on a line boundary", lineBytes);

		AppendLine
		(
			out,
			"%-48s %8s %10s %10s %14s %9s",
			"type",
			"row (B)",
			"lines/row",
			"rows/line",
			"straddling (%)",
			"other (B)"
		);

		for (const TypeInfo* type : types)
		{
			const CacheLineUse use = AnalyzeCacheLines(*type, lineBytes);
			AppendLine
			(
				out,
				"%-48s %8u %10u %10.2f %14.1f %9u",
				type->m_Name,
				use.m_RowBytes,
				use.m_LinesPerRow,
				static_cast<double>(lineBytes) / static_cast<double>(use.m_RowBytes),
				100.0 * static_cast<double>(use.m_StraddlingRows) / static_cast<double>(use.m_PeriodRows),
				use.m_OtherBytes
			);

			if (!isEveryType)
			{
				AppendFields(out, *type, lineBytes);
			}
		}

		return out;
	}
} // namespace reflect
