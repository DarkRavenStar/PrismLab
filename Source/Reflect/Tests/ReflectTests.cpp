// Source/Reflect/Tests/ReflectTests.cpp
// Reflection tests for the generated table input. Registry, field iteration, lookups, attributes, .meta records,
// JSON round trips of nested structs, enums, arrays and vectors, malformed JSON.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <ostream> // doctest prints std::string_view operands through std::ostream; MSVC needs the complete type

#include "doctest/doctest.h"

#include "Extra/ReflectTestTypes.h"
#include "ReflectCommentTagTypes.h"
#include "ReflectTestTypes.h"

#include "Profile/Profile.h"
#include "Reflect/CommandLine.h"
#include "Reflect/JSON.h"
#include "Reflect/ProfileStats.h"
#include "Reflect/Registry.h"
#include "Reflect/VectorOperations.h"

REFLECT_DECLARE_MODULE(REFLECT_TEST_MODULE);

namespace
{
	reflect::Registry& TestRegistry()
	{
		static reflect::Registry registry = []
		{
			reflect::Registry newRegistry = reflect::MakeRegistry();
			REFLECT_MODULE_FUNCTION(REFLECT_TEST_MODULE)(newRegistry);

			return newRegistry;
		}();

		return registry;
	}

	bool FinalizeTestRegistry()
	{
		std::string errors;
		const bool isFinalized = reflect::FinalizeRegistry(TestRegistry(), &errors);

		if (!isFinalized)
		{
			std::fprintf(stderr, "Finalize errors:\n%s", errors.c_str());
		}

		return isFinalized;
	}

	reflect_test::scene::Node MakeNode(int seed)
	{
		reflect_test::scene::Node node;
		node.m_Name = "node \"" + std::to_string(seed) + "\"\n\ttab \\ slash";
		node.m_Transform.m_Scale = 0.1f * static_cast<f32>(seed + 1);
		node.m_Transform.m_Position =
		{
			.x = 1.5f,
			.y = -2.25f,
			.z = 1e-7f,
		};

		node.m_Transform.m_Bounds[1] =
		{
			.x = 3.0f,
			.y = 4.0f,
			.z = 5.0f,
		};

		node.m_Transform.m_Channel = reflect_test::Channel::BLUE;
		node.m_Transform.m_Offset = reflect_test::Offset::BACK;
		node.m_Transform.m_CacheKey = 99;
		node.m_Weights[2] = 200;
		node.m_Ids = { -1, 0, 2147483647 };
		node.m_Points =
		{
			{
				.x = 1,
				.y = 2,
				.z = 3,
			},
			{
				.x = 4,
				.y = 5,
				.z = 6,
			},
		};

		node.m_Channels = { reflect_test::Channel::GREEN, reflect_test::Channel::RED };
		node.m_IsVisible = false;
		node.m_LargeSigned = -9007199254740993LL;
		node.m_LargeUnsigned = 18446744073709551615ULL;
		node.m_Precise = 0.1 + 0.2;
		node.m_SmallSigned = -128;
		node.m_SmallUnsigned = 65535;

		return node;
	}

	bool AreVec3Equal(const reflect_test::Vec3& a, const reflect_test::Vec3& b)
	{
		return a.x == b.x && a.y == b.y && a.z == b.z;
	}

	bool AreNodesEqual(const reflect_test::scene::Node& a, const reflect_test::scene::Node& b)
	{
		const bool areBoundsEqual = std::equal
		(
			a.m_Transform.m_Bounds.begin(),
			a.m_Transform.m_Bounds.end(),
			b.m_Transform.m_Bounds.begin(),
			b.m_Transform.m_Bounds.end(),
			AreVec3Equal
		);

		const bool arePointsEqual =
			std::equal(a.m_Points.begin(), a.m_Points.end(), b.m_Points.begin(), b.m_Points.end(), AreVec3Equal);

		return a.m_Name == b.m_Name &&
			a.m_Transform.m_Scale == b.m_Transform.m_Scale &&
			AreVec3Equal(a.m_Transform.m_Position, b.m_Transform.m_Position) &&
			areBoundsEqual &&
			a.m_Transform.m_Channel == b.m_Transform.m_Channel &&
			a.m_Transform.m_Offset == b.m_Transform.m_Offset &&
			std::memcmp(a.m_Weights, b.m_Weights, sizeof(a.m_Weights)) == 0 &&
			a.m_Ids == b.m_Ids &&
			arePointsEqual &&
			a.m_Channels == b.m_Channels &&
			a.m_IsVisible == b.m_IsVisible &&
			a.m_LargeSigned == b.m_LargeSigned &&
			a.m_LargeUnsigned == b.m_LargeUnsigned &&
			a.m_Precise == b.m_Precise &&
			a.m_SmallSigned == b.m_SmallSigned &&
			a.m_SmallUnsigned == b.m_SmallUnsigned;
	}
} // namespace

TEST_CASE("RegistryFinalizes")
{
	REQUIRE(FinalizeTestRegistry());
	CHECK(reflect::FindType(TestRegistry(), "reflect_test::scene::Transform") != nullptr);
	REQUIRE(reflect::FindType(TestRegistry(), "f32") != nullptr);
	CHECK(reflect::FindType(TestRegistry(), "float") == reflect::FindType(TestRegistry(), "f32"));
	REQUIRE(reflect::TypeOf<reflect_test::scene::Node>(TestRegistry()) != nullptr);
	CHECK
	(
		reflect::TypeOf<reflect_test::scene::Node>(TestRegistry()) ==
		reflect::FindType(TestRegistry(), "reflect_test::scene::Node")
	);

	CHECK(reflect::TypeOf<reflect_test::Channel>(TestRegistry()) != nullptr);
}

// An editor on Windows may save a hand-edited settings or document file with a byte order mark.
TEST_CASE("ReadJSONSkipsAByteOrderMark")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* const type = reflect::FindType(TestRegistry(), "reflect_test::scene::Transform");
	REQUIRE(type != nullptr);
	reflect_test::scene::Transform transform;
	const reflect::JSONResult result = reflect::ReadJSON("\xEF\xBB\xBF{}", &transform, *type, {});
	CHECK_MESSAGE(result.m_IsOk, result.m_Message);
}

// A field whose members run past the end of the struct is refused at finalize, not read or written out of bounds later.
TEST_CASE("FinalizeRefusesAFieldOutsideItsStruct")
{
	for (const u32 offset : { 0u, 4u })
	{
		reflect::Registry registry = reflect::MakeRegistry();
		reflect::FieldInfo field = {};
		field.m_Name = "m_Value";
		field.m_TypeName = "i32";
		field.m_TypeId = reflect::TypeIDOf<i32>();
		field.m_Offset = offset;
		field.m_ElementSize = sizeof(i32);
		field.m_Count = 1;
		reflect::TypeInfo type = {};
		type.m_Name = "reflect_test::Outside";
		type.m_Id = reflect::TypeIDFromName(type.m_Name);
		type.m_Type = reflect::TypeCode::STRUCT;
		type.m_Size = sizeof(i32);
		type.m_AlignmentBytes = alignof(i32);
		type.m_Fields = &field;
		type.m_FieldCount = 1;
		reflect::AddType(registry, &type);
		std::string errors;
		const bool isFinalized = reflect::FinalizeRegistry(registry, &errors);
		CHECK(isFinalized == (offset == 0));

		if (!isFinalized)
		{
			CHECK(errors.find("extend beyond the struct") != std::string::npos);
		}
	}
}

// A plain field takes its element size, a vector field takes the whole std::vector object, and a count other than 1 on a
// field that is not an array is refused.
TEST_CASE("FinalizeMeasuresPlainAndVectorFieldsByTheBytesTouched")
{
	struct Case
	{
		reflect::ContainerType m_Container;
		u32 m_Count;
		u32 m_Offset;
		u32 m_StructSize;
		bool m_IsAccepted;
	};

	const Case cases[] =
	{
		{ reflect::ContainerType::NONE, 1, 0, sizeof(i32), true },
		{ reflect::ContainerType::NONE, 1, sizeof(i32), sizeof(i32), false }, // the member is 4 bytes
		{ reflect::ContainerType::NONE, 0, 0, sizeof(i32), false }, // a count of 0 would make the undo diff compare nothing
		{ reflect::ContainerType::NONE, 2, 0, sizeof(i32), false }, // a count of 2 would make the undo diff read 8 bytes
		{ reflect::ContainerType::VECTOR, 1, 0, sizeof(std::vector<i32>), true },
		{ reflect::ContainerType::VECTOR, 1, sizeof(std::vector<i32>) - 1, sizeof(std::vector<i32>), false },
	};

	for (const Case& testCase : cases)
	{
		reflect::Registry registry = reflect::MakeRegistry();
		reflect::FieldInfo field = {};
		field.m_Name = "m_Value";
		field.m_TypeName = "i32";
		field.m_TypeId = reflect::TypeIDOf<i32>();
		field.m_Offset = testCase.m_Offset;
		field.m_ElementSize = sizeof(i32);
		field.m_Count = testCase.m_Count;
		field.m_Container = testCase.m_Container;
		field.m_VectorOperations =
			testCase.m_Container == reflect::ContainerType::VECTOR
				? reflect::VectorOperationsFor<std::vector<i32>>()
				: nullptr;
		reflect::TypeInfo type = {};
		type.m_Name = "reflect_test::Measured";
		type.m_Id = reflect::TypeIDFromName(type.m_Name);
		type.m_Type = reflect::TypeCode::STRUCT;
		type.m_Size = testCase.m_StructSize;
		type.m_AlignmentBytes = alignof(i32);
		type.m_Fields = &field;
		type.m_FieldCount = 1;
		reflect::AddType(registry, &type);
		std::string errors;
		CHECK(reflect::FinalizeRegistry(registry, &errors) == testCase.m_IsAccepted);
	}
}

// Consumers divide by the element size, so a field of a zero-sized type is refused at finalize.
TEST_CASE("FinalizeRefusesAZeroElementSize")
{
	reflect::Registry registry = reflect::MakeRegistry();
	reflect::TypeInfo emptyType = {};
	emptyType.m_Name = "reflect_test::EmptyHandWritten";
	emptyType.m_Id = reflect::TypeIDFromName(emptyType.m_Name);
	emptyType.m_Type = reflect::TypeCode::STRUCT;
	emptyType.m_AlignmentBytes = 1;
	reflect::FieldInfo field = {};
	field.m_Name = "m_Empty";
	field.m_TypeName = "reflect_test::EmptyHandWritten";
	field.m_TypeId = emptyType.m_Id;
	field.m_Count = 1;
	reflect::TypeInfo type = {};
	type.m_Name = "reflect_test::HoldsEmpty";
	type.m_Id = reflect::TypeIDFromName(type.m_Name);
	type.m_Type = reflect::TypeCode::STRUCT;
	type.m_Size = sizeof(i32);
	type.m_AlignmentBytes = alignof(i32);
	type.m_Fields = &field;
	type.m_FieldCount = 1;
	reflect::AddType(registry, &emptyType);
	reflect::AddType(registry, &type);
	std::string errors;
	CHECK(!reflect::FinalizeRegistry(registry, &errors));
	CHECK(errors.find("element size is zero") != std::string::npos);
}

TEST_CASE("TypeNamesMatchTheCompiler")
{
	CHECK(reflect::TypeNameOf<reflect_test::scene::Transform>() == "reflect_test::scene::Transform");

	CHECK(reflect::TypeNameOf<reflect_test::Channel>() == "reflect_test::Channel");
	CHECK(reflect::TypeNameOf<f32>() == "f32");
	CHECK(reflect::TypeNameOf<int>() == "i32");
}

TEST_CASE("FieldsInDeclarationOrder")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* transformType = reflect::TypeOf<reflect_test::scene::Transform>(TestRegistry());

	REQUIRE(transformType != nullptr);
	// m_UserData is skipped; m_CacheKey is reflected but transient.
	const char* const names[] = { "m_Scale", "m_Position", "m_Bounds",
		"m_Channel", "m_Offset", "m_CacheKey" };

	REQUIRE(transformType->m_FieldCount == 6);
	u32 i = 0;

	for (const reflect::FieldInfo& field : reflect::Fields(*transformType))
	{
		CHECK(std::strcmp(field.m_Name, names[i]) == 0);
		CHECK(field.m_Type != nullptr);
		++i;
	}

	const reflect::FieldInfo* scale = reflect::FindField(*transformType, "m_Scale");
	REQUIRE(scale != nullptr);
	CHECK(scale->m_Offset == offsetof(reflect_test::scene::Transform, m_Scale));
	CHECK(scale->m_Type->m_Type == reflect::TypeCode::F32);
	const reflect::Attribute* minAttribute = reflect::FindAttribute(scale->m_Attributes, scale->m_AttributeCount, "min");

	REQUIRE(minAttribute != nullptr);
	CHECK(std::strcmp(minAttribute->m_Value, "0.01f") == 0);
	CHECK(reflect::FindAttribute(scale->m_Attributes, scale->m_AttributeCount, "ui.drag") != nullptr);

	const reflect::Attribute* category =
		reflect::FindAttribute(transformType->m_Attributes, transformType->m_AttributeCount, "category");

	REQUIRE(category != nullptr);
	CHECK(std::strcmp(category->m_Value, "Scene") == 0);

	const reflect::FieldInfo* bounds = reflect::FindField(*transformType, "m_Bounds");
	REQUIRE(bounds != nullptr);
	CHECK((bounds->m_Container == reflect::ContainerType::ARRAY && bounds->m_Count == 2));
	CHECK(bounds->m_Type == reflect::TypeOf<reflect_test::Vec3>(TestRegistry()));
	const reflect::FieldInfo* cacheKey = reflect::FindField(*transformType, "m_CacheKey");
	REQUIRE(cacheKey != nullptr);
	CHECK((cacheKey->m_Flags & reflect::field_flags::TRANSIENT) != 0);

	CHECK(reflect::FindField(*transformType, "m_UserData") == nullptr);
	CHECK(reflect::FindField(*transformType, "m_Nope") == nullptr);
}

TEST_CASE("EnumsAndRecords")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* offsetType = reflect::TypeOf<reflect_test::Offset>(TestRegistry());
	REQUIRE((offsetType != nullptr && offsetType->m_EnumValueCount == 3));
	CHECK((offsetType->m_IsEnumSigned && offsetType->m_Size == 2));
	const reflect::EnumValue* backValue = reflect::FindEnumValue(*offsetType, "BACK");
	REQUIRE(backValue != nullptr);
	CHECK(backValue->m_Value == -3);
	reflect_test::Offset value = reflect_test::Offset::FORWARD;
	CHECK(reflect::ReadEnum(&value, *offsetType) == 300);
	reflect::WriteEnum(&value, *offsetType, -3);
	CHECK(value == reflect_test::Offset::BACK);

	const std::vector<const reflect::Record*> nodeRecords = reflect::FindRecords(TestRegistry(), "node");

	REQUIRE(nodeRecords.size() == 2);
	const reflect::MetaValue* inputs = reflect::FindEntry(*nodeRecords[0], "inputs");
	REQUIRE((inputs != nullptr && inputs->m_Type == reflect::MetaValueType::LIST && inputs->m_ItemCount == 3));

	CHECK((std::strcmp(inputs->m_Items[0].m_Key, "factor") == 0 &&
		std::strcmp(inputs->m_Items[0].m_Default, "0.5") == 0));

	const reflect::MetaValue* hlsl = reflect::FindEntry(*nodeRecords[0], "hlsl");
	REQUIRE(hlsl != nullptr);
	CHECK(std::strcmp(hlsl->m_Text, "lerp(a, b, factor)") == 0);
}

TEST_CASE("JsonRoundTripNested")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* sceneType = reflect::TypeOf<reflect_test::scene::Scene>(TestRegistry());

	REQUIRE(sceneType != nullptr);
	reflect_test::scene::Scene scene;
	scene.m_Version = 42;

	for (int i = 0; i < 3; ++i)
	{
		scene.m_Nodes.push_back(MakeNode(i));
	}

	for (bool usePrettyPrint : { false, true })
	{
		reflect::JSONOptions options;
		options.m_UsePrettyPrint = usePrettyPrint;
		std::string text;
		reflect::WriteJSON(text, &scene, *sceneType, options);
		CHECK(text.find("m_CacheKey") == std::string::npos); // transient
		CHECK(text.find("\"BLUE\"") != std::string::npos);
		reflect_test::scene::Scene readBack;
		const reflect::JSONResult result = reflect::ReadJSON(text, &readBack, *sceneType, options);
		CHECK_MESSAGE(result.m_IsOk, result.m_Message.c_str());
		REQUIRE(readBack.m_Nodes.size() == 3);
		CHECK(readBack.m_Version == 42);

		for (int i = 0; i < 3; ++i)
		{
			CHECK(AreNodesEqual(readBack.m_Nodes[static_cast<size_t>(i)], scene.m_Nodes[static_cast<size_t>(i)]));
		}

		CHECK(readBack.m_Nodes[0].m_Transform.m_CacheKey == 0); // not written, not read
		// Writing again gives the same bytes.
		std::string again;
		reflect::WriteJSON(again, &readBack, *sceneType, options);
		CHECK(again == text);
	}
}

TEST_CASE("JsonReadIsLenient")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* t = reflect::TypeOf<reflect_test::scene::Transform>(TestRegistry());
	reflect_test::scene::Transform transform;
	transform.m_Scale = 5.0f;
	transform.m_Bounds[1].y = 7.0f;
	const char* text =
		R"( { "m_Unknown": { "a": [1, 2, {"b": null}] }, "m_Channel": 1, "m_Bounds": [ {"x": 1}, {}, {"y": 9} ],
                            "m_Offset": "FORWARD", "m_CacheKey": 77 } )";
	const reflect::JSONResult r = reflect::ReadJSON(text, &transform, *t);
	CHECK_MESSAGE(r.m_IsOk, r.m_Message.c_str());
	CHECK(transform.m_Scale == 5.0f); // missing: kept
	CHECK(transform.m_Channel == reflect_test::Channel::GREEN); // number accepted for enums
	CHECK(transform.m_Offset == reflect_test::Offset::FORWARD);
	CHECK(transform.m_Bounds[0].x == 1.0f);
	// third element of a 2-array ignored, {} keeps the second
	CHECK(transform.m_Bounds[1].y == 7.0f);

	CHECK(transform.m_CacheKey == 0); // transient: skipped
}

TEST_CASE("JsonErrors")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* nodeType = reflect::TypeOf<reflect_test::scene::Node>(TestRegistry());
	const char* const malformedTexts[] =
	{
		"",
		"{",
		"{\"m_Name\": }",
		"{\"m_Name\": \"unterminated}",
		"{\"m_SmallSigned\": 128}",
		"{\"m_SmallUnsigned\": -1}",
		"{\"m_Ids\": [1, 2,]}",
		"{\"m_IsVisible\": 1}",
		"{\"m_Unknown\": maybe}",
		"{\"m_Transform\": {\"m_Channel\": \"PURPLE\"}}",
		"{\"m_Name\": \"x\"} trailing",
		"[1, 2]",
		"{\"m_Name\" \"x\"}",
		"{\"m_Name\": \"\\q\"}",
	};

	for (const char* text : malformedTexts)
	{
		reflect_test::scene::Node n;
		const reflect::JSONResult r = reflect::ReadJSON(text, &n, *nodeType);
		CHECK_MESSAGE(!r.m_IsOk, text);
	}

	// Deep nesting in unknown values is bounded, not a stack overflow.
	std::string deeplyNestedText = "{\"m_Unknown\": " + std::string(10000, '[') + std::string(10000, ']') + "}";
	reflect_test::scene::Node n;
	CHECK(!reflect::ReadJSON(deeplyNestedText, &n, *nodeType).m_IsOk);
}

TEST_CASE("JsonNumberGrammar")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* nodeType = reflect::TypeOf<reflect_test::scene::Node>(TestRegistry());
	const char* const accepted[] = { "0", "-0", "12", "-12.5", "1e2", "1E-2", "1e+2" };
	const char* const rejected[] = { "+1", "01", "-01", "1.", ".1", "1e", "1e+", "--1" };

	for (const char* number : accepted)
	{
		reflect_test::scene::Node node;
		CHECK_MESSAGE(reflect::ReadJSON(std::string("{\"m_Precise\":") + number + "}", &node, *nodeType).m_IsOk, number);
	}

	for (const char* number : rejected)
	{
		reflect_test::scene::Node node;
		CHECK_MESSAGE(!reflect::ReadJSON(std::string("{\"m_Precise\":") + number + "}", &node, *nodeType).m_IsOk, number);
		CHECK_MESSAGE(!reflect::ReadJSON(std::string("{\"m_Unknown\":") + number + "}", &node, *nodeType).m_IsOk, number);
	}
}

// A number that does not fit its field is an error, not another number.
TEST_CASE("JsonRefusesNumbersOutOfRange")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* nodeType = reflect::TypeOf<reflect_test::scene::Node>(TestRegistry());
	const char* const refusedTexts[] =
	{
		"{\"m_Transform\": {\"m_Channel\": 256}}", // u8 enum
		"{\"m_Transform\": {\"m_Channel\": -1}}",
		"{\"m_Transform\": {\"m_Offset\": 32768}}", // i16 enum
		"{\"m_Transform\": {\"m_Offset\": -32769}}",
		"{\"m_Channels\": [256]}",
		"{\"m_Transform\": {\"m_Scale\": 1e39}}", // f32
		"{\"m_Transform\": {\"m_Scale\": -1e39}}",
		"{\"m_Precise\": 1e400}", // f64
		"{\"m_Transform\": {\"m_Scale\": 1e400}}",
	};

	for (const char* text : refusedTexts)
	{
		reflect_test::scene::Node node;
		CHECK_MESSAGE(!reflect::ReadJSON(text, &node, *nodeType).m_IsOk, text);
	}

	// The limits themselves read, and so does a number nothing stores.
	const char* limits = "{\"m_Transform\": {\"m_Channel\": 255, \"m_Offset\": -32768, \"m_Scale\": 3.4028235e+38}, "
						 "\"m_Unknown\": 1e400}";
	reflect_test::scene::Node node;
	const reflect::JSONResult result = reflect::ReadJSON(limits, &node, *nodeType);
	CHECK_MESSAGE(result.m_IsOk, result.m_Message.c_str());
	CHECK(static_cast<u8>(node.m_Transform.m_Channel) == 255);
	CHECK(static_cast<i16>(node.m_Transform.m_Offset) == -32768);
	CHECK(node.m_Transform.m_Scale == std::numeric_limits<f32>::max());
}

TEST_CASE("JsonReadsLongNumbers")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* nodeType = reflect::TypeOf<reflect_test::scene::Node>(TestRegistry());
	// Valid JSON longer than any number our writer produces.
	const std::string longNumber = "2.5" + std::string(100, '0');
	const std::string text = "{\"m_Precise\": " + longNumber + ", \"m_Unknown\": " + longNumber + "}";
	reflect_test::scene::Node node;
	CHECK(reflect::ReadJSON(text, &node, *nodeType).m_IsOk);
	CHECK(node.m_Precise == 2.5);
}

TEST_CASE("JsonStringsRefuseControlCharactersAndLoneSurrogates")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* nodeType = reflect::TypeOf<reflect_test::scene::Node>(TestRegistry());
	const char* const refusedTexts[] =
	{
		"{\"m_Name\": \"a\nb\"}", // a line break as it is, not as \n
		"{\"m_Name\": \"\x01\"}",      "{\"m_Name\": \"a\tb\"}",
		"{\"m_Name\": \"\\udc00\"}", // a low surrogate alone
		"{\"m_Name\": \"a\\udfffb\"}",
		"{\"m_Name\": \"\\ud800\"}", // a high surrogate alone
	};

	for (const char* text : refusedTexts)
	{
		reflect_test::scene::Node node;
		CHECK_MESSAGE(!reflect::ReadJSON(text, &node, *nodeType).m_IsOk, text);
	}

	reflect_test::scene::Node node;
	CHECK(reflect::ReadJSON("{\"m_Name\": \"\\ud83d\\ude00\\u0001\"}", &node, *nodeType).m_IsOk);
	// U+1F600 in UTF-8, then the escaped control character
	CHECK(node.m_Name == "\xf0\x9f\x98\x80\x01");
}

TEST_CASE("HotReloadReplacesTypes")
{
	reflect::Registry registry = reflect::MakeRegistry();
	REFLECT_MODULE_FUNCTION(REFLECT_TEST_MODULE)(registry);
	const size_t typeCount = registry.m_Types.size();
	REFLECT_MODULE_FUNCTION(REFLECT_TEST_MODULE)(registry); // a reloaded module registers again
	CHECK(registry.m_Types.size() == typeCount);
	CHECK(reflect::FindRecords(registry, "node").size() == 2);
	CHECK(reflect::FinalizeRegistry(registry, nullptr));
}

TEST_CASE("TypedRecordTables")
{
	struct Row
	{
		const char* m_Name;
		u32 m_Value;
	};

	static const Row rows[] =
	{
		{ .m_Name = "a", .m_Value = 1 },
		{ .m_Name = "b", .m_Value = 2 },
	};

	reflect::Registry registry = reflect::MakeRegistry();
	reflect::AddTypedRecords(registry, "row", rows, 2, sizeof(Row));
	// the same table again (hot reload) replaces itself
	reflect::AddTypedRecords(registry, "row", rows, 2, sizeof(Row));
	const std::vector<std::span<const Row>> tables = reflect::FindTypedRecords<Row>(registry, "row");

	REQUIRE(tables.size() == 1);
	CHECK(tables[0].size() == 2);
	CHECK(tables[0][1].m_Value == 2);
	CHECK(reflect::FindTypedRecords<Row>(registry, "other").empty());
	// a reader built for another row size gets nothing
	CHECK(reflect::FindTypedRecords<u64>(registry, "row").empty());
}

TEST_CASE("SameFileNameInTwoFolders")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* tag = reflect::TypeOf<reflect_test::extra::Tag>(TestRegistry());
	REQUIRE(tag != nullptr);
	CHECK((tag->m_FieldCount == 1 && reflect::FindField(*tag, "m_Id") != nullptr));
}

// Command-line flags generated from the type tables (Reflect/CommandLine.h).
TEST_CASE("CommandLineSetsEveryFieldType")
{
	REQUIRE(FinalizeTestRegistry());
	reflect_test::scene::Transform transform;
	reflect_test::scene::Node node;
	reflect_test::scene::Scene scene;
	reflect_test::scene::PlotProbe probe;
	reflect_test::scene::NarrowNumbers narrow;
	const reflect::CommandLineTarget targets[] =
	{
		{
			.m_Prefix = "t",
			.m_TypeName = "reflect_test::scene::Transform",
			.m_Object = &transform,
		},
		{
			.m_Prefix = "n",
			.m_TypeName = "reflect_test::scene::Node",
			.m_Object = &node,
		},
		{
			.m_Prefix = "s",
			.m_TypeName = "reflect_test::scene::Scene",
			.m_Object = &scene,
		},
		{
			.m_Prefix = "p",
			.m_TypeName = "reflect_test::scene::PlotProbe",
			.m_Object = &probe,
		},
		{
			.m_Prefix = "w",
			.m_TypeName = "reflect_test::scene::NarrowNumbers",
			.m_Object = &narrow,
		},
	};

	const reflect::CommandLineAlias aliases[] =
	{
		{ .m_Flag = "scale", .m_Target = "t.scale" },
	};

	const char* argv[] =
	{
		"program",
		"positional",
		"--t.scale=2.5",
		"--t.position.x=1.5",
		"--t.channel=blue",
		"--t.offset",
		"back",
		"--n.is-visible=false",
		"--n.name=hello",
		"--n.large-signed=-9000000000",
		"--n.precise=0.5",
		"--n.small-unsigned=65535",
		"--n.large-unsigned=18446744073709551615",
		"--n.small-signed=-100",
		"--s.version=-7",
		"--p.count=4000000000",
		"--w.medium=-32768",
		"--w.tiny=+255",
	};

	reflect::CommandLineResult result =
		reflect::ParseCommandLine(TestRegistry(), static_cast<int>(std::size(argv)), argv, targets, aliases);

	CHECK_MESSAGE(result.m_IsOk, result.m_Error);
	CHECK(result.m_Positional.size() == 1);
	CHECK(transform.m_Scale == 2.5f);
	CHECK(transform.m_Position.x == 1.5f);
	CHECK(transform.m_Channel == reflect_test::Channel::BLUE);
	CHECK(transform.m_Offset == reflect_test::Offset::BACK);
	CHECK(!node.m_IsVisible);
	CHECK(node.m_Name == "hello");
	CHECK(node.m_LargeSigned == -9000000000LL);
	CHECK(node.m_Precise == 0.5);
	CHECK(node.m_SmallUnsigned == 65535);
	CHECK(node.m_LargeUnsigned == 18446744073709551615ULL);
	CHECK(node.m_SmallSigned == -100);
	CHECK(scene.m_Version == -7);
	CHECK(probe.m_Count == 4000000000u);
	CHECK(narrow.m_Medium == -32768);
	CHECK(narrow.m_Tiny == 255);

	// The smallest i64 has no positive counterpart.
	const char* smallest[] = { "program", "--n.large-signed=-9223372036854775808" };
	result = reflect::ParseCommandLine(TestRegistry(), 2, smallest, targets, aliases);
	CHECK_MESSAGE(result.m_IsOk, result.m_Error);
	CHECK(node.m_LargeSigned == std::numeric_limits<i64>::min());

	// A bool flag without a value means true; an alias is another spelling of a flag.
	const char* second[] = { "program", "--n.is-visible", "--scale", "4" };
	result = reflect::ParseCommandLine(TestRegistry(), 4, second, targets, aliases);
	CHECK_MESSAGE(result.m_IsOk, result.m_Error);
	CHECK(node.m_IsVisible);
	CHECK(transform.m_Scale == 4.0f);

	const char* separated[] = { "program", "--n.is-visible", "false", "remaining" };
	result = reflect::ParseCommandLine(TestRegistry(), 4, separated, targets, aliases);
	CHECK_MESSAGE(result.m_IsOk, result.m_Error);
	CHECK_FALSE(node.m_IsVisible);
	REQUIRE(result.m_Positional.size() == 1);
	CHECK(result.m_Positional[0] == "remaining");

	// a following word that reads as a bool is the flag's value, also when it is a number
	const char* numeric[] = { "program", "--n.is-visible", "0", "1" };
	result = reflect::ParseCommandLine(TestRegistry(), 4, numeric, targets, aliases);
	CHECK_MESSAGE(result.m_IsOk, result.m_Error);
	CHECK_FALSE(node.m_IsVisible);
	REQUIRE(result.m_Positional.size() == 1);
	CHECK(result.m_Positional[0] == "1");

	const char* bare[] = { "program", "--n.is-visible", "remaining" };
	result = reflect::ParseCommandLine(TestRegistry(), 3, bare, targets, aliases);
	CHECK_MESSAGE(result.m_IsOk, result.m_Error);
	CHECK(node.m_IsVisible);
	REQUIRE(result.m_Positional.size() == 1);
	CHECK(result.m_Positional[0] == "remaining");
}

TEST_CASE("CommandLineNamesTheFirstFlagWithAnEmptyValue")
{
	REQUIRE(FinalizeTestRegistry());
	reflect_test::scene::Node node;
	const reflect::CommandLineTarget targets[] =
	{
		{
			.m_Prefix = "n",
			.m_TypeName = "reflect_test::scene::Node",
			.m_Object = &node,
		},
	};

	const auto flagWithoutValue = [&](std::vector<const char*> argv)
	{
		argv.insert(argv.begin(), "program");
		const reflect::CommandLineResult result =
			reflect::ParseCommandLine(TestRegistry(), static_cast<int>(argv.size()), argv.data(), targets, {});

		CHECK_MESSAGE(result.m_IsOk, result.m_Error);

		return result.m_FlagWithoutValue;
	};

	CHECK(flagWithoutValue({ "--n.name=" }) == "--n.name");
	CHECK(flagWithoutValue({ "--n.name", "" }) == "--n.name");
	CHECK(flagWithoutValue({ "--n.name=a.txt" }).empty());
	CHECK(flagWithoutValue({ "--n.name=folder=" }).empty()); // the value itself ends with a '='
	CHECK(flagWithoutValue({ "--n.name", "folder=" }).empty());
}

TEST_CASE("CommandLineReportsBadInput")
{
	REQUIRE(FinalizeTestRegistry());
	reflect_test::scene::Transform transform;
	reflect_test::scene::Node node;
	const reflect::CommandLineTarget targets[] =
	{
		{
			.m_Prefix = "t",
			.m_TypeName = "reflect_test::scene::Transform",
			.m_Object = &transform,
		},
		{
			.m_Prefix = "n",
			.m_TypeName = "reflect_test::scene::Node",
			.m_Object = &node,
		},
	};

	auto parse = [&](const char* flag)
	{
		const char* argv[] = { "program", flag };

		return reflect::ParseCommandLine(TestRegistry(), 2, argv, targets);
	};

	CHECK(!parse("--n.is-visible=maybe").m_IsOk);
	CHECK(!parse("--t.cache-key=5").m_IsOk); // a transient field is no flag
	CHECK(transform.m_CacheKey == 0);
	CHECK(!parse("--t.nope=1").m_IsOk); // unknown field
	CHECK(!parse("--zzz.scale=1").m_IsOk); // unknown prefix
	CHECK(!parse("--t.scale=0.001").m_IsOk); // below min = 0.01
	CHECK(!parse("--t.scale=abc").m_IsOk); // not a number
	CHECK(!parse("--t.scale=nan").m_IsOk); // NaN is outside every min / max
	CHECK(!parse("--t.scale=1e39").m_IsOk); // does not fit f32
	CHECK(!parse("--t.position.x=-1e39").m_IsOk); // the same without a min
	CHECK(!parse("--n.large-unsigned= -1").m_IsOk); // a space before the sign
	CHECK(!parse("--n.large-unsigned=+-1").m_IsOk); // two signs
	CHECK(!parse("--n.large-signed=-9223372036854775809").m_IsOk); // below i64
	CHECK(!parse("--n.small-signed=-").m_IsOk); // a sign alone
	CHECK(!parse("--t.channel=purple").m_IsOk); // not an enum value
	CHECK(!parse("--n.small-signed=200").m_IsOk); // does not fit i8
	CHECK(!parse("--n.small-unsigned=-1").m_IsOk); // negative into unsigned
	CHECK(!parse("--n.ids=1").m_IsOk); // vectors are not supported
	CHECK(!parse("--t.position=1").m_IsOk); // a struct needs a field name
	CHECK(!parse("--n.name").m_IsOk); // missing value
	CHECK(parse("--help").m_WantsHelp);
	// strtod would take these; a flag value is plain decimal text
	CHECK(!parse("--t.position.x=inf").m_IsOk);
	CHECK(!parse("--t.position.x=0x1p3").m_IsOk);
	CHECK(!parse("--t.position.x= 1").m_IsOk);
	CHECK(!parse("--n.precise=1e999").m_IsOk); // overflows to infinity
	CHECK(!parse("--t.channel=3").m_IsOk); // a number of a plain enum must be a declared value
	CHECK(!parse("--t.channel= 7").m_IsOk); // a space before the number
	CHECK(parse("--t.channel=7").m_IsOk);
	CHECK(transform.m_Channel == reflect_test::Channel::BLUE);
}

// A denormal result is a valid number, and a Flags enum takes a combination of bits as a number.
TEST_CASE("CommandLineAcceptsDenormalsAndFlagsEnumNumbers")
{
	REQUIRE(FinalizeTestRegistry());
	reflect_test::scene::Node node;
	reflect_test::comment::Light light;
	const reflect::CommandLineTarget targets[] =
	{
		{
			.m_Prefix = "n",
			.m_TypeName = "reflect_test::scene::Node",
			.m_Object = &node,
		},
		{
			.m_Prefix = "l",
			.m_TypeName = "reflect_test::comment::Light",
			.m_Object = &light,
		},
	};

	auto parse = [&](const char* flag)
	{
		const char* argv[] = { "program", flag };

		return reflect::ParseCommandLine(TestRegistry(), 2, argv, targets);
	};

	CHECK(parse("--n.precise=1e-310").m_IsOk);
	CHECK((node.m_Precise > 0.0 && node.m_Precise < 1e-300));
	CHECK(parse("--l.mode=3").m_IsOk); // not a declared value, but Mode is a Flags enum
	CHECK(static_cast<u8>(light.m_Mode) == 3);
	CHECK(!parse("--l.mode=256").m_IsOk); // does not fit u8
	CHECK(!parse("--l.mode=-1").m_IsOk);
	CHECK(static_cast<u8>(light.m_Mode) == 3);
	CHECK(parse("--l.mode=on").m_IsOk);
	CHECK(light.m_Mode == reflect_test::comment::Mode::ON);
}

// An unsigned 8-byte Flags enum takes every number up to the largest u64 and refuses a negative one.
TEST_CASE("CommandLineParsesUnsignedWideFlagsEnumNumbers")
{
	REQUIRE(FinalizeTestRegistry());
	reflect_test::comment::WideMaskHolder holder;
	const reflect::CommandLineTarget targets[] =
	{
		{
			.m_Prefix = "w",
			.m_TypeName = "reflect_test::comment::WideMaskHolder",
			.m_Object = &holder,
		},
	};

	auto parse = [&](const char* flag)
	{
		const char* argv[] = { "program", flag };

		return reflect::ParseCommandLine(TestRegistry(), 2, argv, targets);
	};

	CHECK(parse("--w.mask=9223372036854775808").m_IsOk); // one above the largest i64
	CHECK(static_cast<u64>(holder.m_Mask) == (u64{ 1 } << 63));
	CHECK(parse("--w.mask=18446744073709551615").m_IsOk);
	CHECK(static_cast<u64>(holder.m_Mask) == ~u64{ 0 });
	CHECK(!parse("--w.mask=-1").m_IsOk);
	CHECK(!parse("--w.mask=18446744073709551616").m_IsOk); // does not fit u64
	CHECK(static_cast<u64>(holder.m_Mask) == ~u64{ 0 });
	CHECK(parse("--w.mask=low").m_IsOk);
	CHECK(holder.m_Mask == reflect_test::comment::WideMask::LOW);
}

TEST_CASE("CommandLineHelpListsFlagsWithRangesAndTooltips")
{
	REQUIRE(FinalizeTestRegistry());
	reflect_test::scene::Transform transform;
	const reflect::CommandLineTarget targets[] =
	{
		{
			.m_Prefix = "t",
			.m_TypeName = "reflect_test::scene::Transform",
			.m_Object = &transform,
		},
	};

	const std::string help = reflect::CommandLineHelp(TestRegistry(), targets);
	CHECK(help.find("--t.scale=<f32>  [0.010000 .. inf]") != std::string::npos);
	// nested struct fields are listed
	CHECK(help.find("--t.position.x=<f32>") != std::string::npos);

	CHECK(help.find("--t.cache-key") == std::string::npos); // transient fields are not flags
	CHECK(help.find("--help") != std::string::npos);
	CHECK(reflect::FlagNameOfField("m_WorkerThreadCount") == "worker-thread-count");
	// an acronym is one word of the flag
	CHECK(reflect::FlagNameOfField("m_UIScale") == "ui-scale");
	CHECK(reflect::FlagNameOfField("m_HasBC7") == "has-bc7");
	CHECK(reflect::FlagNameOfField("m_MaterialXName") == "material-x-name");
	CHECK(reflect::FlagNameOfField("m_IR") == "ir");
	CHECK(reflect::FlagNameOfField("m_ShouldUseHLSL") == "should-use-hlsl");
	CHECK(reflect::FlagNameOfField("FORWARD") == "forward");
}

// Fields tagged `plot` become profile plot series named "<Type>.<field>"; untagged and non-numeric fields do not.
TEST_CASE("PlotStatsSendsTaggedNumericFields")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* type = reflect::TypeOf<reflect_test::scene::PlotProbe>(TestRegistry());
	REQUIRE(type != nullptr);
	reflect_test::scene::PlotProbe probe;
	probe.m_Count = 7;
	probe.m_Milliseconds = 1.5f;
	probe.m_IsBusy = true;
	reflect::PlotNames names;
	// The series go to Tracy and the system tracer, which a test cannot read back; the names table is what they get.
	const u32 sent = reflect::PlotStats(names, *type, &probe);
	CHECK(sent == 3);
	CHECK(names.m_Names.size() == 3);
	const auto hasName = [&names](const char* name)
	{
		return std::find(names.m_Names.begin(), names.m_Names.end(), name) != names.m_Names.end();
	};

	CHECK(hasName("reflect_test::scene::PlotProbe.m_Count"));
	CHECK(hasName("reflect_test::scene::PlotProbe.m_Milliseconds"));
	CHECK(!hasName("reflect_test::scene::PlotProbe.m_NotPlotted"));
	CHECK(!hasName("reflect_test::scene::PlotProbe.m_Label")); // tagged, but not a number
	REQUIRE(names.m_Series.size() == 3);
	CHECK(names.m_Series[0].m_ValueType == reflect::TypeCode::U32);
	// The probe holds a std::string, so it need not be standard-layout and offsetof is not portable for it.
	const auto offsetInProbe = [&probe](const void* member)
	{
		return static_cast<std::size_t>(static_cast<const char*>(member) - reinterpret_cast<const char*>(&probe));
	};

	CHECK(names.m_Series[0].m_Offset == offsetInProbe(&probe.m_Count));
	CHECK(names.m_Series[1].m_ValueType == reflect::TypeCode::F32);
	CHECK(names.m_Series[1].m_Offset == offsetInProbe(&probe.m_Milliseconds));
	CHECK(names.m_Series[2].m_ValueType == reflect::TypeCode::BOOL);
	CHECK(names.m_Series[2].m_Offset == offsetInProbe(&probe.m_IsBusy));
	// The same names are reused on the next call.
	CHECK(reflect::PlotStats(names, *type, &probe) == 3);
	CHECK(names.m_Names.size() == 3);
}

// The `plot` attributes of a type are searched at its first call only; another field table gives a new list.
TEST_CASE("PlotStatsSearchesTheFieldsOfATypeOnce")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* number = reflect::TypeOf<f32>(TestRegistry());
	REQUIRE(number != nullptr);
	const reflect::Attribute plot[] =
	{
		{ .m_Key = "plot", .m_Value = "" },
	};

	reflect::FieldInfo fields[2] = {};

	for (u32 i = 0; i < 2; ++i)
	{
		fields[i].m_Name = i == 0 ? "m_First" : "m_Second";
		fields[i].m_Offset = i * static_cast<u32>(sizeof(f32));
		fields[i].m_Type = number;
		fields[i].m_Attributes = plot;
		fields[i].m_AttributeCount = 1;
	}

	reflect::TypeInfo type{};
	type.m_Name = "Probe";
	type.m_Fields = fields;
	type.m_FieldCount = 2;
	const f32 values[2] = { 1.0f, 2.0f };

	reflect::PlotNames names;
	CHECK(reflect::PlotStats(names, type, values) == 2);
	REQUIRE(names.m_Series.size() == 2);
	CHECK(names.m_Series[1].m_Offset == sizeof(f32));
	CHECK(names.m_Series[1].m_ValueType == reflect::TypeCode::F32);
	const char* firstName = names.m_Names[0].c_str();

	fields[1].m_AttributeCount = 0; // not looked at again: both series are still sent
	CHECK(reflect::PlotStats(names, type, values) == 2);
	CHECK(names.m_Series.size() == 2);

	reflect::FieldInfo replacedFields[1] = { fields[0] };
	type.m_Fields = replacedFields;
	type.m_FieldCount = 1;
	CHECK(reflect::PlotStats(names, type, values) == 1);
	CHECK(names.m_Types.size() == 1);
	CHECK(names.m_Series.size() == 3);
	CHECK(names.m_Names.size() == 3);
	CHECK(names.m_Names[0].c_str() == firstName); // the profiler may still read the old names
}

TEST_CASE("CommentTagsReachTheTables")
{
	REQUIRE(FinalizeTestRegistry());
	const reflect::TypeInfo* light = reflect::TypeOf<reflect_test::comment::Light>(TestRegistry());
	REQUIRE(light != nullptr);
	// m_Skipped is dropped by Skip = true; the other four members are reflected.
	CHECK(light->m_FieldCount == 4);
	CHECK(reflect::FindField(*light, "m_Skipped") == nullptr);
	const reflect::Attribute* inspect = reflect::FindAttribute(light->m_Attributes, light->m_AttributeCount, "Inspect");

	REQUIRE(inspect != nullptr);
	CHECK(std::strcmp(inspect->m_Value, "true") == 0);
	const reflect::Attribute* debugName = reflect::FindAttribute(light->m_Attributes, light->m_AttributeCount, "DebugName");

	REQUIRE(debugName != nullptr);
	CHECK(std::strcmp(debugName->m_Value, "Light settings") == 0);

	// Two tags above one member (one property per line) add up.
	const reflect::FieldInfo* intensity = reflect::FindField(*light, "m_Intensity");
	REQUIRE(intensity != nullptr);
	CHECK(reflect::FindAttribute(intensity->m_Attributes, intensity->m_AttributeCount, "Serialize") != nullptr);

	CHECK(reflect::FindAttribute(intensity->m_Attributes, intensity->m_AttributeCount, "DebugName") != nullptr);

	const reflect::FieldInfo* radius = reflect::FindField(*light, "m_Radius");
	REQUIRE(radius != nullptr);
	const reflect::Attribute* tooltip = reflect::FindAttribute(radius->m_Attributes, radius->m_AttributeCount, "Tooltip");

	REQUIRE(tooltip != nullptr);
	CHECK(std::strcmp(tooltip->m_Value, "Radius, in metres, with a comma") == 0);
	CHECK(reflect::FindAttribute(radius->m_Attributes, radius->m_AttributeCount, "Max") != nullptr);
	const reflect::Attribute* step = reflect::FindAttribute(radius->m_Attributes, radius->m_AttributeCount, "Step");

	REQUIRE(step != nullptr);
	CHECK(std::strcmp(step->m_Value, "0.5f") == 0);
	// The consumers (inspector, command line) look keys up in lower case; the preferred comment form stores .Tooltip, .Min ...
	// as written, so the lookup must not care about case, and the numbers parse although they carry the C++ "f" suffix.
	const reflect::Attribute* lowerTooltip = reflect::FindAttribute(radius->m_Attributes, radius->m_AttributeCount, "tooltip");

	REQUIRE(lowerTooltip != nullptr);
	CHECK(std::strcmp(lowerTooltip->m_Value, "Radius, in metres, with a comma") == 0);
	CHECK(reflect::FindAttribute(radius->m_Attributes, radius->m_AttributeCount, "max") != nullptr);
	const reflect::Attribute* lowerStep = reflect::FindAttribute(radius->m_Attributes, radius->m_AttributeCount, "step");

	REQUIRE(lowerStep != nullptr);
	CHECK(std::strtod(lowerStep->m_Value, nullptr) == 0.5);
	CHECK(reflect::FindAttribute(radius->m_Attributes, radius->m_AttributeCount, "toolti") == nullptr);

	const reflect::Attribute* widget = reflect::FindAttribute(radius->m_Attributes, radius->m_AttributeCount, "Widget");

	REQUIRE(widget != nullptr);
	CHECK(std::strcmp(widget->m_Value, "slider") == 0);

	const reflect::FieldInfo* cacheKey = reflect::FindField(*light, "m_CacheKey");
	REQUIRE(cacheKey != nullptr);
	CHECK((cacheKey->m_Flags & reflect::field_flags::TRANSIENT) != 0);
	CHECK(reflect::FindField(*light, "m_Mode") != nullptr);
	CHECK(reflect::TypeOf<reflect_test::comment::Mode>(TestRegistry()) != nullptr);
	CHECK(reflect::TypeOf<reflect_test::comment::MacroBeside>(TestRegistry()) != nullptr);

	const reflect::TypeInfo* lighting = reflect::TypeOf<reflect_test::comment::Lighting>(TestRegistry());

	REQUIRE(lighting != nullptr);
	const reflect::Attribute* source = reflect::FindAttribute(lighting->m_Attributes, lighting->m_AttributeCount, "HlslSource");

	REQUIRE(source != nullptr);
	const reflect::Attribute* hlsl = reflect::FindAttribute(lighting->m_Attributes, lighting->m_AttributeCount, "Hlsl");

	REQUIRE(hlsl != nullptr);
	CHECK(std::strcmp(hlsl->m_Value, "true") == 0);
	CHECK(std::strstr(source->m_Value, "struct LightData") != nullptr);
	CHECK(std::strstr(source->m_Value, "float3 m_Color;") != nullptr);
	CHECK(std::strstr(source->m_Value, "uint m_Flags;") != nullptr);
}

TEST_CASE("BuiltinTypesAreOneConstantTableSharedByEveryRegistry")
{
	reflect::Registry first = reflect::MakeRegistry();
	reflect::Registry second = reflect::MakeRegistry();
	const reflect::TypeInfo* u32InFirst = reflect::FindType(first, "u32");
	const reflect::TypeInfo* u32InSecond = reflect::FindType(second, "u32");
	REQUIRE(u32InFirst != nullptr);
	CHECK(u32InFirst == u32InSecond); // the same constant row, not a copy in mutable global storage
	CHECK(u32InFirst->m_Size == 4);
	CHECK(reflect::FindType(first, "unsigned int") == u32InFirst); // spelled aliases resolve to it
}

TEST_CASE("AddType refuses a type whose id collides with a different name")
{
	constexpr u64 COLLIDING_TYPE_ID = 0x123456789ABCDEF0ull; // Forced id to exercise hash-collision handling.

	reflect::Registry registry = reflect::MakeRegistry();
	reflect::TypeInfo one{};
	one.m_Name = "a::One";
	one.m_Namespace = "a";
	one.m_Id = COLLIDING_TYPE_ID;
	one.m_Type = reflect::TypeCode::STRUCT;
	one.m_Size = 4;
	one.m_AlignmentBytes = 4;

	reflect::TypeInfo two{};
	two.m_Name = "b::Two";
	two.m_Namespace = "b";
	two.m_Id = COLLIDING_TYPE_ID;
	two.m_Type = reflect::TypeCode::STRUCT;
	two.m_Size = 8;
	two.m_AlignmentBytes = 4;

	reflect::AddType(registry, &one);
	reflect::AddType(registry, &two);
	CHECK(reflect::FindTypeByID(registry, COLLIDING_TYPE_ID) == &one);

	std::string errors;
	CHECK_FALSE(reflect::FinalizeRegistry(registry, &errors));
	CHECK(errors.find("a::One") != std::string::npos);
	CHECK(errors.find("b::Two") != std::string::npos);

	// Re-adding the same name with the same id still replaces it (hot reload).
	reflect::Registry reloadRegistry = reflect::MakeRegistry();
	reflect::TypeInfo original{};
	original.m_Name = "a::One";
	original.m_Namespace = "a";
	original.m_Id = reflect::TypeIDFromName("a::One");
	original.m_Type = reflect::TypeCode::STRUCT;
	original.m_Size = 4;
	original.m_AlignmentBytes = 4;

	reflect::TypeInfo reloaded = original;
	reloaded.m_Size = 8;

	reflect::AddType(reloadRegistry, &original);
	reflect::AddType(reloadRegistry, &reloaded);
	std::string reloadErrors;
	CHECK(reflect::FinalizeRegistry(reloadRegistry, &reloadErrors));
	CHECK(reloadErrors.empty());
	CHECK(reflect::FindType(reloadRegistry, "a::One") == &reloaded);

	// A user type whose id collides with a builtin must not replace the builtin.
	reflect::Registry builtinRegistry = reflect::MakeRegistry();
	const reflect::TypeInfo* builtinU32 = reflect::FindType(builtinRegistry, "u32");
	REQUIRE(builtinU32 != nullptr);

	reflect::TypeInfo impostor{};
	impostor.m_Name = "fake::NotU32";
	impostor.m_Namespace = "fake";
	impostor.m_Id = builtinU32->m_Id;
	impostor.m_Type = reflect::TypeCode::STRUCT;
	impostor.m_Size = 16;
	impostor.m_AlignmentBytes = 4;

	reflect::AddType(builtinRegistry, &impostor);
	CHECK(reflect::FindType(builtinRegistry, "u32") == builtinU32);
	std::string builtinErrors;
	CHECK_FALSE(reflect::FinalizeRegistry(builtinRegistry, &builtinErrors));
	CHECK(builtinErrors.find("u32") != std::string::npos);
	CHECK(builtinErrors.find("fake::NotU32") != std::string::npos);
}
