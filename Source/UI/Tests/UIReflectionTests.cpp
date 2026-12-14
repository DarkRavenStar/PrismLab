// Source/UI/Tests/UIReflectionTests.cpp
// The canvas statistics and the text types are in the registry, and the canvas statistics carry the plot tags the editor reads.
#include <limits>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Reflect/ProfileStats.h"
#include "Reflect/Registry.h"
#include "Reflect/VectorOperations.h"
#include "UI/Canvas.h"
#include "UI/Inspector.h"
#include "UI/UIReflection.h"

TEST_CASE("CanvasStatsAreReflectedAndPlotted")
{
	reflect::Registry registry = reflect::MakeRegistry();
	REQUIRE(ui::RegisterUIReflection(registry));
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	const reflect::TypeInfo* stats = reflect::FindType(registry, "ui::CanvasStats");
	REQUIRE(stats != nullptr);
	CHECK(stats->m_FieldCount == 6);
	CHECK(reflect::FindType(registry, "ui::TextStyle") != nullptr);
	// Three fields carry `plot`: they become profile series; the other three do not.
	reflect::PlotNames names;
	ui::CanvasStats value;
	value.m_VisibleNodeCount = 7;
	value.m_CpuMilliseconds = 1.5f;
	CHECK(reflect::PlotStats(names, *stats, &value) == 3);
	CHECK(names.m_Names.size() == 3);
}

// A container field is not one value of its element type: it is shown as the list of its elements.
TEST_CASE("InspectorShowsAVectorOfStringsAsAList")
{
	struct Holder
	{
		std::vector<std::string> m_Names;
	};

	reflect::TypeInfo stringType{};
	stringType.m_Name = "std::string";
	stringType.m_Type = reflect::TypeCode::STRING;
	stringType.m_Size = sizeof(std::string);
	reflect::FieldInfo field{};
	field.m_Name = "m_Names";
	field.m_Count = 1;
	field.m_Container = reflect::ContainerType::VECTOR;
	field.m_VectorOperations = reflect::VectorOperationsFor<std::vector<std::string>>();
	field.m_Type = &stringType;
	reflect::TypeInfo holderType{};
	holderType.m_Name = "Holder";
	holderType.m_Type = reflect::TypeCode::STRUCT;
	holderType.m_Fields = &field;
	holderType.m_FieldCount = 1;

	std::vector<ui::InspectorRow> rows;
	ui::BuildInspectorRows(holderType, rows);
	REQUIRE(rows.size() == 1);
	CHECK(rows[0].m_Widget == ui::InspectorWidget::READ_ONLY_TEXT);

	Holder holder;
	char text[32];
	CHECK(std::string(ui::InspectorValueText(rows[0], &holder, text)) == "[]");
	holder.m_Names = { "alpha", "beta" };
	CHECK(std::string(ui::InspectorValueText(rows[0], &holder, text)) == "[alpha, beta]");
	// A list longer than the buffer ends in dots instead of half an element.
	holder.m_Names = { "alpha", "beta", "a name that does not fit the rest of the buffer" };
	CHECK(std::string(ui::InspectorValueText(rows[0], &holder, text)) == "[alpha, beta, ...]");
}

// A range with one declared side stays open on the other: "max" alone must not forbid negative values.
TEST_CASE("InspectorRangeWithOneDeclaredSideIsOpenOnTheOther")
{
	constexpr reflect::Attribute MAXIMUM_ONLY[] =
	{
		{ .m_Key = "max", .m_Value = "10" },
	};

	constexpr reflect::Attribute MINIMUM_ONLY[] =
	{
		{ .m_Key = "min", .m_Value = "2" },
	};

	reflect::TypeInfo floatType{};
	floatType.m_Name = "f32";
	floatType.m_Type = reflect::TypeCode::F32;
	floatType.m_Size = sizeof(f32);
	reflect::TypeInfo unsignedType{};
	unsignedType.m_Name = "u32";
	unsignedType.m_Type = reflect::TypeCode::U32;
	unsignedType.m_Size = sizeof(u32);
	reflect::FieldInfo fields[3] = {};
	fields[0].m_Name = "m_Capped";
	fields[0].m_Attributes = MAXIMUM_ONLY;
	fields[0].m_AttributeCount = 1;
	fields[0].m_Type = &floatType;
	fields[1].m_Name = "m_Floored";
	fields[1].m_Attributes = MINIMUM_ONLY;
	fields[1].m_AttributeCount = 1;
	fields[1].m_Type = &unsignedType;
	fields[2].m_Name = "m_Free";
	fields[2].m_Type = &floatType;
	reflect::TypeInfo holderType{};
	holderType.m_Name = "Ranges";
	holderType.m_Type = reflect::TypeCode::STRUCT;
	holderType.m_Fields = fields;
	holderType.m_FieldCount = 3;

	std::vector<ui::InspectorRow> rows;
	ui::BuildInspectorRows(holderType, rows);
	REQUIRE(rows.size() == 3);
	CHECK(rows[0].m_Minimum == -static_cast<f64>(std::numeric_limits<f32>::max()));
	CHECK(rows[0].m_Maximum == 10.0);
	CHECK(rows[1].m_Minimum == 2.0);
	CHECK(rows[1].m_Maximum == static_cast<f64>(std::numeric_limits<u32>::max()));
	CHECK(rows[2].m_Minimum == 0.0);
	CHECK(rows[2].m_Maximum == 0.0);
}
