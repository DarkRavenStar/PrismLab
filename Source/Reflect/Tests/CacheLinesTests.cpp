// Source/Reflect/Tests/CacheLinesTests.cpp
// The cache-line numbers of hand-written type tables against values worked out by hand.
#include <string>

#include "doctest/doctest.h"

#include "Reflect/CacheLines.h"
#include "Reflect/Registry.h"

namespace
{
	constexpr u32 LINE_BYTES = 64;

	reflect::TypeInfo RowType(
		const char* name,
		u32 size,
		reflect::FieldInfo* fields,
		u32 fieldCount
	)
	{
		reflect::TypeInfo type = {};
		type.m_Name = name;
		type.m_Id = reflect::TypeIdFromName(name); // AddType replaces a type of the same id
		type.m_Type = reflect::TypeCode::STRUCT;
		type.m_Size = size;
		type.m_Fields = fields;
		type.m_FieldCount = fieldCount;

		return type;
	}
}  // namespace

TEST_CASE("CacheLinesCountTheRowsThatStraddleALine")
{
	// 48 B rows start at 0, 48, 96 and 144 of every 192 B: the second and the third cross a line boundary.
	const reflect::CacheLineUse use =
		reflect::AnalyzeCacheLines(RowType("Row48", 48, nullptr, 0), LINE_BYTES);

	CHECK(use.m_LinesPerRow == 1);
	CHECK(use.m_PeriodRows == 4);
	CHECK(use.m_StraddlingRows == 2);

	// 12 B rows: of 16 starts in 192 B only those at 56 B and 60 B within a line cross it.
	const reflect::CacheLineUse small =
		reflect::AnalyzeCacheLines(RowType("Row12", 12, nullptr, 0), LINE_BYTES);

	CHECK(small.m_PeriodRows == 16);
	CHECK(small.m_StraddlingRows == 2);

	// A multiple of the line never straddles.
	const reflect::CacheLineUse wide =
		reflect::AnalyzeCacheLines(RowType("Row128", 128, nullptr, 0), LINE_BYTES);

	CHECK(wide.m_LinesPerRow == 2);
	CHECK(wide.m_StraddlingRows == 0);
}

TEST_CASE("CacheLinesSeparateReflectedBytesFromTheRest")
{
	reflect::FieldInfo fields[2] = {};
	fields[0].m_Name = "m_Flag";
	fields[0].m_ElementSize = 1;
	fields[0].m_Count = 1;
	fields[1].m_Name = "m_Values";
	fields[1].m_Offset = 4;
	fields[1].m_ElementSize = 4;
	fields[1].m_Count = 3;
	fields[1].m_Container = reflect::ContainerType::ARRAY;
	const reflect::CacheLineUse use =
		reflect::AnalyzeCacheLines(RowType("Row", 16, fields, 2), LINE_BYTES);

	CHECK(use.m_ReflectedBytes == 13);
	CHECK(use.m_OtherBytes == 3);
}

TEST_CASE("CacheLineReportFiltersByNameAndListsTheFields")
{
	reflect::FieldInfo field = {};
	field.m_Name = "m_Values";
	field.m_Offset = 60;
	field.m_ElementSize = 4;
	field.m_Count = 2;
	field.m_Container = reflect::ContainerType::ARRAY;
	reflect::TypeInfo wanted = RowType("test::Wanted", 68, &field, 1);
	reflect::TypeInfo other = RowType("test::Other", 8, nullptr, 0);
	reflect::Registry registry = reflect::MakeRegistry();
	reflect::AddType(registry, &wanted);
	reflect::AddType(registry, &other);

	const std::string one = reflect::CacheLineReport(registry, "Wanted", LINE_BYTES);
	CHECK(one.find("test::Wanted") != std::string::npos);
	CHECK(one.find("test::Other") == std::string::npos);
	CHECK(one.find("lines 0-1") != std::string::npos);
	CHECK(one.find("16.00 elements per line") != std::string::npos);

	const std::string all =
		reflect::CacheLineReport(registry, reflect::CACHE_LINE_ALL_TYPES, LINE_BYTES);

	CHECK(all.find("test::Other") < all.find("test::Wanted"));
	CHECK(all.find("m_Values") == std::string::npos);

	CHECK(reflect::CacheLineReport(registry, "NoSuchType", LINE_BYTES).empty());
	CHECK(reflect::CacheLineReport(registry, "Wanted", 0).empty());
}
