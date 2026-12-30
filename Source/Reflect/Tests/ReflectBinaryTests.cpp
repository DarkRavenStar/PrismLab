// Source/Reflect/Tests/ReflectBinaryTests.cpp
// Binary format tests: round trips, agreement with JSON, the version field, schema changes between writing and reading, and
// corrupt input.

#include <cmath>
#include <cstring>
#include <limits>
#include <ostream> // IWYU pragma: keep, doctest prints std::string_view operands through std::ostream
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "ReflectBinaryTestTypes.h"
#include "ReflectTestTypes.h"

#include "Core/Allocator.h"
#include "Core/Array.h"
#include "Reflect/Binary.h"
#include "Reflect/JSON.h"
#include "Reflect/Registry.h"

REFLECT_DECLARE_MODULE(REFLECT_TEST_MODULE);

namespace
{
	namespace binary = reflect_test::binary;

	constexpr u32 FUZZ_BITS_PER_BYTE = 8;
	constexpr u32 TREE_DEPTH_BEYOND_LIMIT = 300;
	constexpr u64 HUGE_ELEMENT_COUNT = 1ull << 40;
	// Byte offsets of the header fields the tests write by hand (Docs/Modules/Reflect.md: a 32-byte header).
	constexpr size_t HEADER_OFFSET_FORMAT_VERSION = 4;
	constexpr size_t HEADER_OFFSET_SCHEMA_BYTES = 12;
	constexpr size_t HEADER_OFFSET_PAYLOAD_BYTES = 24;

	reflect::Registry& TestRegistry()
	{
		static reflect::Registry registry = []
		{
			reflect::Registry newRegistry = reflect::MakeRegistry();
			REFLECT_MODULE_FUNCTION(REFLECT_TEST_MODULE)(newRegistry);
			std::string errors;
			const bool isFinalized = reflect::FinalizeRegistry(newRegistry, &errors);
			REQUIRE_MESSAGE(isFinalized, errors);

			return newRegistry;
		}();

		return registry;
	}

	template <typename T>
	const reflect::TypeInfo& TypeInfoOf()
	{
		const reflect::TypeInfo* type = reflect::TypeOf<T>(TestRegistry());
		REQUIRE(type != nullptr);

		return *type;
	}

	template <typename T>
	std::vector<u8> ToBytes(const T& object, u32 documentVersion = 0)
	{
		core::Array<u8> output(core::HeapAllocator());
		const reflect::BinaryStatus status = reflect::WriteBinary
		(
			output,
			&object,
			TypeInfoOf<T>(),
			{ .m_DocumentVersion = documentVersion },
			core::HeapAllocator()
		);

		REQUIRE(status == reflect::BinaryStatus::OK);

		return std::vector<u8>(output.begin(), output.end());
	}

	template <typename T>
	reflect::BinaryStatus FromBytes(const std::vector<u8>& bytes, T& object)
	{
		return reflect::ReadBinary(bytes, &object, TypeInfoOf<T>(), core::HeapAllocator()).m_Status;
	}

	reflect_test::scene::Node MakeNode(i32 seed)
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

	template <typename T>
	std::string ToJSON(const T& object)
	{
		std::string text;
		reflect::WriteJSON(text, &object, TypeInfoOf<T>());

		return text;
	}

	binary::DocumentBefore MakeDocumentBefore()
	{
		binary::DocumentBefore document;
		document.m_Widened = 200;
		document.m_IntegerToFloat = -7;
		document.m_WholeFloatToInteger = 42.0f;
		document.m_Name = "kept";
		document.m_RemovedText = "gone";
		document.m_RemovedList = { "a", "bb", "ccc" };
		document.m_Items =
		{
			{ .m_Kept = 1.5f, .m_RemovedInner = 11 },
			{ .m_Kept = 2.5f, .m_RemovedInner = 22 },
		};

		document.m_Single = { .m_Kept = 3.5f, .m_RemovedInner = 33 };
		document.m_ShrinkingArray = { 1, 2, 3, 4 };
		document.m_GrowingArray = { 5, 6 };
		document.m_VectorToArray = { 10, 20, 30, 40 };
		document.m_ArrayToVector = { 7, 8, 9 };
		document.m_Mode = binary::ModeBefore::AUTO;
		document.m_Cache = 555;

		return document;
	}

	// Appends the file format's variable-length integer: 7 bits per byte, low bits first.
	void AppendVarint(std::vector<u8>& bytes, u64 value)
	{
		while (value > 0x7F)
		{
			bytes.push_back(static_cast<u8>((value & 0x7F) | 0x80));
			value >>= 7;
		}

		bytes.push_back(static_cast<u8>(value));
	}

	void AppendU64(std::vector<u8>& bytes, u64 value)
	{
		for (u32 i = 0; i < sizeof(value); ++i)
		{
			bytes.push_back(static_cast<u8>(value >> (i * 8)));
		}
	}

	// Puts a hand-written schema and payload behind a valid header.
	std::vector<u8> MakeFile(const std::vector<u8>& schema, const std::vector<u8>& payload)
	{
		std::vector<u8> bytes(reflect::BINARY_HEADER_BYTES, 0);
		const u32 magic = reflect::BINARY_MAGIC;
		const u16 formatVersion = reflect::BINARY_FORMAT_VERSION;
		const u32 schemaBytes = static_cast<u32>(schema.size());
		const u64 payloadBytes = payload.size();
		std::memcpy(bytes.data(), &magic, sizeof(magic));
		std::memcpy(bytes.data() + HEADER_OFFSET_FORMAT_VERSION, &formatVersion, sizeof(formatVersion));
		std::memcpy(bytes.data() + HEADER_OFFSET_SCHEMA_BYTES, &schemaBytes, sizeof(schemaBytes));
		std::memcpy(bytes.data() + HEADER_OFFSET_PAYLOAD_BYTES, &payloadBytes, sizeof(payloadBytes));
		bytes.insert(bytes.end(), schema.begin(), schema.end());
		bytes.insert(bytes.end(), payload.begin(), payload.end());

		return bytes;
	}

	const u8 TYPE_U32 = static_cast<u8>(reflect::TypeCode::U32);
	const u8 TYPE_STRUCT = static_cast<u8>(reflect::TypeCode::STRUCT);
	const u8 CONTAINER_NONE = static_cast<u8>(reflect::ContainerType::NONE);
	const u8 CONTAINER_VECTOR = static_cast<u8>(reflect::ContainerType::VECTOR);

	// One struct with one field; the caller's schema bytes for a root of that struct.
	std::vector<u8> MakeOneFieldSchema(u64 nameHash, u8 container, u8 typeCode, bool hasTypeIndex)
	{
		std::vector<u8> schema;
		schema.push_back(TYPE_STRUCT);
		AppendVarint(schema, 0); // root is type 0
		AppendVarint(schema, 1); // one type
		schema.push_back(TYPE_STRUCT);
		AppendVarint(schema, 1); // one field
		AppendU64(schema, nameHash);
		schema.push_back(container);
		schema.push_back(typeCode);

		if (hasTypeIndex)
		{
			AppendVarint(schema, 0);
		}

		return schema;
	}

	// The root has one vector of a struct with no fields, so its elements cost no wire bytes.
	std::vector<u8> MakeEmptyElementsSchema(u64 nameHash)
	{
		std::vector<u8> schema;
		schema.push_back(TYPE_STRUCT);
		AppendVarint(schema, 0); // root is type 0
		AppendVarint(schema, 2); // two types
		schema.push_back(TYPE_STRUCT);
		AppendVarint(schema, 1); // one field
		AppendU64(schema, nameHash);
		schema.push_back(CONTAINER_VECTOR);
		schema.push_back(TYPE_STRUCT);
		AppendVarint(schema, 1); // of type 1
		schema.push_back(TYPE_STRUCT);
		AppendVarint(schema, 0); // no fields

		return schema;
	}

	// Types: 0 (the root) a vector of type 1, type 1 a vector of type 2, type 2 a struct with no fields.
	std::vector<u8> MakeNestedVectorsSchema(u64 outerNameHash, u64 innerNameHash)
	{
		std::vector<u8> schema;
		schema.push_back(TYPE_STRUCT);
		AppendVarint(schema, 0); // root is type 0
		AppendVarint(schema, 3); // three types
		const u64 nameHashes[] = { outerNameHash, innerNameHash };

		for (u32 type = 0; type < 2; ++type)
		{
			schema.push_back(TYPE_STRUCT);
			AppendVarint(schema, 1); // one field
			AppendU64(schema, nameHashes[type]);
			schema.push_back(CONTAINER_VECTOR);
			schema.push_back(TYPE_STRUCT);
			AppendVarint(schema, type + 1); // of the next type
		}

		schema.push_back(TYPE_STRUCT);
		AppendVarint(schema, 0); // no fields

		return schema;
	}

	// The root has one struct member of type `memberType`; type 1 has no fields. Type 0 as the member type is a struct
	// that contains itself by value.
	std::vector<u8> MakeStructMemberSchema(u32 memberType)
	{
		std::vector<u8> schema;
		schema.push_back(TYPE_STRUCT);
		AppendVarint(schema, 0); // root is type 0
		AppendVarint(schema, 2); // two types
		schema.push_back(TYPE_STRUCT);
		AppendVarint(schema, 1); // one field
		AppendU64(schema, 1); // a name no current field has
		schema.push_back(CONTAINER_NONE);
		schema.push_back(TYPE_STRUCT);
		AppendVarint(schema, memberType);
		schema.push_back(TYPE_STRUCT);
		AppendVarint(schema, 0); // no fields

		return schema;
	}

	// Whether the JSON of `source` reads into `target`: what the binary reader refuses, JSON has to refuse too.
	template <typename Source, typename Target>
	bool CanReadAsJSON(const Source& source, Target& target)
	{
		return reflect::ReadJSON(ToJSON(source), &target, TypeInfoOf<Target>()).m_IsOk;
	}
} // namespace

namespace
{
	// Hands out memory until its budget is spent, then refuses: the output array of a write that runs out half way.
	struct BudgetAllocation
	{
		u64 m_RemainingBytes = 0;
	};

	void* BudgetAllocate(void* context, u64 size, u64 alignment)
	{
		BudgetAllocation& budget = *static_cast<BudgetAllocation*>(context);

		if (size > budget.m_RemainingBytes)
		{
			return nullptr;
		}

		budget.m_RemainingBytes -= size;

		return core::Allocate(core::HeapAllocator(), size, alignment);
	}

	bool BudgetResize(void*, void*, u64, u64, u64)
	{
		return false;
	}

	void BudgetFree(void*, void* memory, u64 size, u64 alignment)
	{
		core::Free(core::HeapAllocator(), memory, size, alignment);
	}

	constexpr core::AllocatorFunctions BUDGET_FUNCTIONS =
	{
		.m_Allocate = BudgetAllocate,
		.m_Resize = BudgetResize,
		.m_Free = BudgetFree,
	};
} // namespace

TEST_CASE("binary: a write that runs out of memory leaves the output empty, never half a file")
{
	constexpr u64 BUDGET_STEP_BYTES = 8;
	constexpr u64 BUDGET_LIMIT_BYTES = 1 << 20;
	reflect_test::scene::Scene scene;

	for (i32 i = 0; i < 5; ++i)
	{
		scene.m_Nodes.push_back(MakeNode(i));
	}

	u32 refusedCount = 0;
	bool isWritten = false;

	for (u64 bytes = 0; bytes < BUDGET_LIMIT_BYTES && !isWritten; bytes += BUDGET_STEP_BYTES)
	{
		BudgetAllocation budget = { .m_RemainingBytes = bytes };
		const core::Allocator limited = { .m_Context = &budget, .m_Functions = &BUDGET_FUNCTIONS };
		core::Array<u8> output(limited);
		const reflect::BinaryStatus status =
			reflect::WriteBinary(output, &scene, TypeInfoOf<reflect_test::scene::Scene>(), {}, core::HeapAllocator());

		isWritten = status == reflect::BinaryStatus::OK;

		if (!isWritten)
		{
			CHECK(status == reflect::BinaryStatus::OUT_OF_MEMORY);
			CHECK(output.m_Count == 0);
			++refusedCount;
		}
	}

	CHECK(isWritten);
	CHECK(refusedCount > 0);
}

// A struct whose field has no element type, as after a FinalizeRegistry that was not run or failed.
TEST_CASE("binary: a field whose type is not resolved is refused, not dereferenced")
{
	reflect::FieldInfo field = {};
	field.m_Name = "m_Missing";
	field.m_Container = reflect::ContainerType::NONE;
	field.m_ElementSize = sizeof(i32);
	field.m_Count = 1;
	field.m_Type = nullptr;
	reflect::TypeInfo unresolved = {};
	unresolved.m_Name = "test::Unresolved";
	unresolved.m_Type = reflect::TypeCode::STRUCT;
	unresolved.m_Size = sizeof(i32);
	unresolved.m_Fields = &field;
	unresolved.m_FieldCount = 1;
	i32 object = 0;

	core::Array<u8> output(core::HeapAllocator());
	CHECK
	(
		reflect::WriteBinary(output, &object, unresolved, {}, core::HeapAllocator()) == reflect::BinaryStatus::UNRESOLVED_TYPE
	);

	CHECK(std::strcmp(reflect::GetBinaryStatusName(reflect::BinaryStatus::UNRESOLVED_TYPE), "UNRESOLVED_TYPE") == 0);

	// Bytes that are a valid file of another type: the read is refused before it parses anything.
	const std::vector<u8> bytes = ToBytes(reflect_test::scene::Scene{});
	CHECK
	(
		reflect::ReadBinary(bytes, &object, unresolved, core::HeapAllocator()).m_Status ==
		reflect::BinaryStatus::UNRESOLVED_TYPE
	);
}

TEST_CASE("binary: nested structs, arrays, vectors and strings round trip")
{
	reflect_test::scene::Scene scene;
	scene.m_Version = 12;

	for (i32 i = 0; i < 5; ++i)
	{
		scene.m_Nodes.push_back(MakeNode(i));
	}

	scene.m_Nodes[3].m_Ids.clear();
	scene.m_Nodes[3].m_Points.clear();

	reflect_test::scene::Scene readBack;
	CHECK(FromBytes(ToBytes(scene), readBack) == reflect::BinaryStatus::OK);
	CHECK(ToJSON(readBack) == ToJSON(scene));
	REQUIRE(readBack.m_Nodes.size() == 5);
	CHECK(readBack.m_Nodes[0].m_LargeUnsigned == 18446744073709551615ULL);
	CHECK(readBack.m_Nodes[0].m_Precise == 0.1 + 0.2);
	CHECK(readBack.m_Nodes[3].m_Ids.empty());
}

TEST_CASE("binary: reading replaces existing vector contents")
{
	binary::Mixed source;
	source.m_Words = { "only" };

	binary::Mixed target;
	target.m_Words = { "old", "older", "oldest" };
	target.m_Inner =
	{
		{ .m_Kept = 1.0f, .m_RemovedInner = 2 },
	};

	CHECK(FromBytes(ToBytes(source), target) == reflect::BinaryStatus::OK);
	REQUIRE(target.m_Words.size() == 1);
	CHECK(target.m_Words[0] == "only");
	CHECK(target.m_Inner.empty());
}

TEST_CASE("binary: floats keep the values JSON cannot store")
{
	binary::FloatSet source;
	source.m_Infinity = std::numeric_limits<f32>::infinity();
	source.m_NegativeInfinity = -std::numeric_limits<f32>::infinity();
	source.m_NotANumber = std::numeric_limits<f32>::quiet_NaN();
	source.m_Smallest = std::numeric_limits<f64>::denorm_min();
	source.m_NegativeZero = -0.0f;

	binary::FloatSet readBack;
	CHECK(FromBytes(ToBytes(source), readBack) == reflect::BinaryStatus::OK);
	CHECK(std::isinf(readBack.m_Infinity));
	CHECK(readBack.m_Infinity > 0.0f);
	CHECK(std::isinf(readBack.m_NegativeInfinity));
	CHECK(readBack.m_NegativeInfinity < 0.0f);
	CHECK(std::isnan(readBack.m_NotANumber));
	CHECK(readBack.m_Smallest == std::numeric_limits<f64>::denorm_min());
	CHECK(std::signbit(readBack.m_NegativeZero));
}

TEST_CASE("binary: the header carries the document version and the root type")
{
	binary::Mixed source;
	const std::vector<u8> bytes = ToBytes(source, 1234);

	reflect::BinaryHeader header;
	REQUIRE(reflect::ReadBinaryHeader(bytes, header) == reflect::BinaryStatus::OK);
	CHECK(header.m_FormatVersion == reflect::BINARY_FORMAT_VERSION);
	CHECK(header.m_DocumentVersion == 1234);
	CHECK(header.m_RootTypeId == TypeInfoOf<binary::Mixed>().m_Id);
	CHECK(reflect::BINARY_HEADER_BYTES + header.m_SchemaBytes + header.m_PayloadBytes == bytes.size());

	binary::Mixed readBack;
	const reflect::BinaryReadResult result =
		reflect::ReadBinary(bytes, &readBack, TypeInfoOf<binary::Mixed>(), core::HeapAllocator());

	CHECK(result.m_Status == reflect::BinaryStatus::OK);
	CHECK(result.m_DocumentVersion == 1234);
	CHECK(result.m_Offset == bytes.size());
}

TEST_CASE("binary: the root type id in the header is informational")
{
	binary::IntegerValue source;
	source.m_Value = 200;
	std::vector<u8> bytes = ToBytes(source);

	SUBCASE("a file of one type reads into another")
	{
		binary::ByteValue target;
		CHECK(FromBytes(bytes, target) == reflect::BinaryStatus::OK);
		CHECK(target.m_Value == 200);
	}

	SUBCASE("an id no type has")
	{
		// The id is the eight bytes before the payload size, at offset 16 of the header.
		constexpr size_t ROOT_TYPE_ID_OFFSET = 16;

		for (size_t i = 0; i < sizeof(u64); ++i)
		{
			bytes[ROOT_TYPE_ID_OFFSET + i] = 0xA5;
		}

		reflect::BinaryHeader header;
		REQUIRE(reflect::ReadBinaryHeader(bytes, header) == reflect::BinaryStatus::OK);
		CHECK(header.m_RootTypeId == 0xA5A5A5A5A5A5A5A5ull);

		binary::IntegerValue target;
		CHECK(FromBytes(bytes, target) == reflect::BinaryStatus::OK);
		CHECK(target.m_Value == 200);
	}
}

TEST_CASE("binary: transient fields are neither written nor read")
{
	binary::DocumentBefore source = MakeDocumentBefore();
	binary::DocumentBefore withOtherCache = source;
	withOtherCache.m_Cache = 999;
	CHECK(ToBytes(source) == ToBytes(withOtherCache));

	binary::DocumentBefore readBack;
	readBack.m_Cache = 31;
	CHECK(FromBytes(ToBytes(source), readBack) == reflect::BinaryStatus::OK);
	CHECK(readBack.m_Cache == 31);
}

TEST_CASE("binary: added, removed and reordered fields are tolerated")
{
	binary::DocumentAfter after;
	REQUIRE(FromBytes(ToBytes(MakeDocumentBefore()), after) == reflect::BinaryStatus::OK);

	CHECK(after.m_Name == "kept");
	CHECK(after.m_Added == "default"); // not in the file: keeps its value
	CHECK(after.m_Cache == 123);

	SUBCASE("number widths and float / integer conversions")
	{
		CHECK(after.m_Widened == 200);
		CHECK(after.m_IntegerToFloat == -7.0);
		CHECK(after.m_WholeFloatToInteger == 42);
	}

	SUBCASE("nested structs with changed fields, in vectors too")
	{
		REQUIRE(after.m_Items.size() == 2);
		CHECK(after.m_Items[1].m_Kept == 2.5f);
		CHECK(after.m_Items[1].m_AddedInner == 77);
		CHECK(after.m_Single.m_Kept == 3.5f);
		CHECK(after.m_Single.m_AddedInner == 77);
	}

	SUBCASE("array lengths: extra elements are dropped, missing ones keep their value")
	{
		CHECK(after.m_ShrinkingArray[0] == 1);
		CHECK(after.m_ShrinkingArray[1] == 2);
		CHECK(after.m_GrowingArray[0] == 5);
		CHECK(after.m_GrowingArray[1] == 6);
		CHECK(after.m_GrowingArray[2] == 8);
		CHECK(after.m_GrowingArray[3] == 8);
	}

	SUBCASE("a vector and a fixed array can replace each other")
	{
		CHECK(after.m_VectorToArray[0] == 10);
		CHECK(after.m_VectorToArray[1] == 20);
		REQUIRE(after.m_ArrayToVector.size() == 3);
		CHECK(after.m_ArrayToVector[2] == 9);
	}

	SUBCASE("enums match by value name, not number")
	{
		CHECK(after.m_Mode == binary::ModeAfter::AUTO);
	}
}

TEST_CASE("binary: changes JSON refuses are refused too")
{
	SUBCASE("a string became a number")
	{
		binary::TextValue source;
		source.m_Value = "12";
		binary::IntegerValue target;
		CHECK(FromBytes(ToBytes(source), target) == reflect::BinaryStatus::TYPE_MISMATCH);
		CHECK(!CanReadAsJSON(source, target));
	}

	SUBCASE("a value became a list")
	{
		binary::IntegerValue source;
		binary::ListValue target;
		CHECK(FromBytes(ToBytes(source), target) == reflect::BinaryStatus::TYPE_MISMATCH);
		CHECK(!CanReadAsJSON(source, target));
	}

	SUBCASE("a number too large for the new type")
	{
		binary::IntegerValue source;
		source.m_Value = 300;
		binary::ByteValue target;
		CHECK(FromBytes(ToBytes(source), target) == reflect::BinaryStatus::VALUE_OUT_OF_RANGE);
		CHECK(!CanReadAsJSON(source, target));
	}

	SUBCASE("a negative number into an unsigned type")
	{
		binary::IntegerValue source;
		source.m_Value = -1;
		binary::ByteValue target;
		CHECK(FromBytes(ToBytes(source), target) == reflect::BinaryStatus::VALUE_OUT_OF_RANGE);
		CHECK(!CanReadAsJSON(source, target));
	}

	SUBCASE("a fraction into an integer")
	{
		binary::FloatValue source;
		source.m_Value = 1.5f;
		binary::IntegerValue target;
		CHECK(FromBytes(ToBytes(source), target) == reflect::BinaryStatus::VALUE_OUT_OF_RANGE);
		CHECK(!CanReadAsJSON(source, target));
	}

	SUBCASE("an enum value whose name was removed")
	{
		binary::ModeBeforeValue source;
		source.m_Value = binary::ModeBefore::ON;
		binary::ModeRemovedValue target;
		CHECK(FromBytes(ToBytes(source), target) == reflect::BinaryStatus::UNKNOWN_ENUM_VALUE);
		CHECK(!CanReadAsJSON(source, target));
	}

	SUBCASE("a number beyond the range of a narrower float")
	{
		binary::DoubleValue source;
		source.m_Value = 1e39;
		binary::FloatValue target;
		CHECK(FromBytes(ToBytes(source), target) == reflect::BinaryStatus::VALUE_OUT_OF_RANGE);
		CHECK(!CanReadAsJSON(source, target));
	}

	SUBCASE("a stored integer that does not fit an enum")
	{
		binary::IntegerValue source;
		binary::ModeBeforeValue target;

		for (i32 refused : { 300, -1 })
		{
			source.m_Value = refused;
			CHECK(FromBytes(ToBytes(source), target) == reflect::BinaryStatus::VALUE_OUT_OF_RANGE);
			CHECK(!CanReadAsJSON(source, target));
		}

		source.m_Value = 2;
		CHECK(FromBytes(ToBytes(source), target) == reflect::BinaryStatus::OK);
		CHECK(target.m_Value == binary::ModeBefore::AUTO);
	}

	SUBCASE("an enum number that does not fit a narrower enum with the same numbers")
	{
		binary::ModeWideValue source;
		source.m_Value = static_cast<binary::ModeWide>(300);
		binary::ModeBeforeValue target;
		CHECK(FromBytes(ToBytes(source), target) == reflect::BinaryStatus::VALUE_OUT_OF_RANGE);
		CHECK(!CanReadAsJSON(source, target));
	}

	SUBCASE("an enum number that does not fit a renumbered narrower enum")
	{
		binary::ModeAfterValue source;
		source.m_Value = static_cast<binary::ModeAfter>(300);
		binary::ModeBeforeValue target;
		CHECK(FromBytes(ToBytes(source), target) == reflect::BinaryStatus::VALUE_OUT_OF_RANGE);
		CHECK(!CanReadAsJSON(source, target));
	}
}

TEST_CASE("binary: an enum number without a name is kept, as in JSON")
{
	binary::ModeBeforeValue source;
	source.m_Value = static_cast<binary::ModeBefore>(200);
	binary::ModeRemovedValue target;
	CHECK(FromBytes(ToBytes(source), target) == reflect::BinaryStatus::OK);
	CHECK(static_cast<u8>(target.m_Value) == 200);

	binary::ModeRemovedValue fromJson;
	CHECK(CanReadAsJSON(source, fromJson));
	CHECK(static_cast<u8>(fromJson.m_Value) == 200);
}

TEST_CASE("binary: runs of packed structs round trip and fall back when a field changes")
{
	binary::PointCloud source;

	for (u32 i = 0; i < 100; ++i)
	{
		const f32 value = static_cast<f32>(i);
		source.m_Points.push_back
		(
			{
				.x = value,
				.y = value * 2.0f,
				.z = value * 3.0f,
				.m_Tag = i,
			}
		);

		source.m_Weights.push_back(value * 0.5f);
		source.m_Flags.push_back(i % 2 == 0 ? 1 : 0);
	}

	SUBCASE("same layout")
	{
		binary::PointCloud readBack;
		REQUIRE(FromBytes(ToBytes(source), readBack) == reflect::BinaryStatus::OK);
		REQUIRE(readBack.m_Points.size() == 100);
		CHECK(std::memcmp(readBack.m_Points.data(), source.m_Points.data(), 100 * sizeof(binary::PackedPoint)) == 0);

		CHECK(readBack.m_Weights == source.m_Weights);
		CHECK(readBack.m_Flags == source.m_Flags);
	}

	SUBCASE("narrower member and wider floats")
	{
		binary::PointCloudNarrow readBack;
		REQUIRE(FromBytes(ToBytes(source), readBack) == reflect::BinaryStatus::OK);
		REQUIRE(readBack.m_Points.size() == 100);
		CHECK(readBack.m_Points[42].y == 84.0f);
		CHECK(readBack.m_Points[42].m_Tag == 42);
		CHECK(readBack.m_Weights[42] == 21.0);
	}
}

TEST_CASE("binary: recursive types and structs with no fields")
{
	SUBCASE("a tree of the same struct")
	{
		binary::TreeNode root;
		root.m_Name = "root";
		root.m_Children.resize(2);
		root.m_Children[1].m_Name = "second";
		root.m_Children[1].m_Children.resize(1);
		root.m_Children[1].m_Children[0].m_Name = "leaf";

		binary::TreeNode readBack;
		REQUIRE(FromBytes(ToBytes(root), readBack) == reflect::BinaryStatus::OK);
		CHECK(readBack.m_Children[1].m_Children[0].m_Name == "leaf");
	}

	SUBCASE("a deeper tree than the nesting limit is refused, not a stack overflow")
	{
		binary::TreeNode root;
		binary::TreeNode* node = &root;

		for (u32 i = 0; i < TREE_DEPTH_BEYOND_LIMIT; ++i)
		{
			node->m_Children.resize(1);
			node = &node->m_Children[0];
		}

		binary::TreeNode readBack;
		CHECK(FromBytes(ToBytes(root), readBack) == reflect::BinaryStatus::NESTING_TOO_DEEP);
	}

	SUBCASE("a vector of empty structs")
	{
		binary::HoldsEmpty source;
		source.m_Items.resize(7);
		source.m_Tail = 99;

		binary::HoldsEmpty readBack;
		REQUIRE(FromBytes(ToBytes(source), readBack) == reflect::BinaryStatus::OK);
		CHECK(readBack.m_Items.size() == 7);
		CHECK(readBack.m_Tail == 99);
	}

	SUBCASE("empty structs do not become strings")
	{
		binary::HoldsEmpty source;
		binary::HoldsStringItems readBack;
		// nothing to convert
		CHECK(FromBytes(ToBytes(source), readBack) == reflect::BinaryStatus::OK);

		source.m_Items.resize(7);
		CHECK(FromBytes(ToBytes(source), readBack) == reflect::BinaryStatus::TYPE_MISMATCH);
		CHECK(!CanReadAsJSON(source, readBack));
	}

	SUBCASE("a short vector of large elements still reads")
	{
		constexpr u64 MARKED_WORD = 127;
		binary::HoldsKilobytes source;
		source.m_Items.resize(3);
		source.m_Items[2].m_Words[MARKED_WORD] = 42;

		binary::HoldsKilobytes readBack;
		REQUIRE(FromBytes(ToBytes(source), readBack) == reflect::BinaryStatus::OK);
		REQUIRE(readBack.m_Items.size() == 3);
		CHECK(readBack.m_Items[2].m_Words[MARKED_WORD] == 42);
	}
}

TEST_CASE("binary: corrupt input ends in a status, never a crash")
{
	reflect_test::scene::Scene scene;
	scene.m_Nodes.push_back(MakeNode(1));
	const std::vector<u8> good = ToBytes(scene);

	SUBCASE("every truncation")
	{
		for (size_t length = 0; length < good.size(); ++length)
		{
			std::vector<u8> shortened(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(length));

			reflect_test::scene::Scene readBack;
			CHECK(FromBytes(shortened, readBack) != reflect::BinaryStatus::OK);
		}
	}

	SUBCASE("trailing bytes")
	{
		std::vector<u8> extended = good;
		extended.push_back(0);
		reflect_test::scene::Scene readBack;
		CHECK(FromBytes(extended, readBack) == reflect::BinaryStatus::MALFORMED);
	}

	SUBCASE("not this format")
	{
		std::vector<u8> changed = good;
		changed[0] = 'X';
		reflect_test::scene::Scene readBack;
		CHECK(FromBytes(changed, readBack) == reflect::BinaryStatus::BAD_MAGIC);
	}

	SUBCASE("a newer container layout")
	{
		std::vector<u8> changed = good;
		changed[HEADER_OFFSET_FORMAT_VERSION] = static_cast<u8>(reflect::BINARY_FORMAT_VERSION + 1);
		reflect_test::scene::Scene readBack;
		CHECK(FromBytes(changed, readBack) == reflect::BinaryStatus::UNSUPPORTED_FORMAT_VERSION);
	}

	SUBCASE("every single-bit change is handled")
	{
		// A flip may still produce a valid file (a changed number), so only the absence of a crash is checked.
		u32 rejectedCount = 0;

		for (size_t byteIndex = 0; byteIndex < good.size(); ++byteIndex)
		{
			for (u32 bit = 0; bit < FUZZ_BITS_PER_BYTE; ++bit)
			{
				std::vector<u8> changed = good;
				changed[byteIndex] = static_cast<u8>(changed[byteIndex] ^ (1u << bit));
				reflect_test::scene::Scene readBack;
				rejectedCount += FromBytes(changed, readBack) != reflect::BinaryStatus::OK ? 1 : 0;
			}
		}

		CHECK(rejectedCount > 0);
	}

	SUBCASE("a vector count far larger than the data")
	{
		const u64 nameHash = TypeInfoOf<binary::ListValue>().m_Fields[0].m_NameHash;
		std::vector<u8> payload;
		AppendVarint(payload, HUGE_ELEMENT_COUNT);
		const std::vector<u8> bytes = MakeFile(MakeOneFieldSchema(nameHash, CONTAINER_VECTOR, TYPE_U32, false), payload);

		binary::ListValue readBack;
		CHECK(FromBytes(bytes, readBack) == reflect::BinaryStatus::TRUNCATED);
		CHECK(readBack.m_Value.empty());

		// The same hand-built file with a true count reads, so the format built here is the reader's.
		std::vector<u8> goodPayload;
		AppendVarint(goodPayload, 1);
		goodPayload.insert(goodPayload.end(), { 5, 0, 0, 0 });
		const std::vector<u8> goodBytes =
			MakeFile(MakeOneFieldSchema(nameHash, CONTAINER_VECTOR, TYPE_U32, false), goodPayload);

		REQUIRE(FromBytes(goodBytes, readBack) == reflect::BinaryStatus::OK);
		CHECK(readBack.m_Value == std::vector<i32>{ 5 });
	}

	SUBCASE("a vector of empty wire elements that are large locally")
	{
		// Locally the element is 1 KiB, so 2^24 of them would be 16 GiB from a file of a few dozen bytes.
		constexpr u64 ZERO_WIRE_ELEMENT_LIMIT = 1ull << 24;
		const u64 nameHash = TypeInfoOf<binary::HoldsKilobytes>().m_Fields[0].m_NameHash;
		std::vector<u8> payload;
		AppendVarint(payload, ZERO_WIRE_ELEMENT_LIMIT);

		binary::HoldsKilobytes readBack;
		CHECK(FromBytes(MakeFile(MakeEmptyElementsSchema(nameHash), payload), readBack) == reflect::BinaryStatus::MALFORMED);

		CHECK(readBack.m_Items.empty());

		std::vector<u8> goodPayload;
		AppendVarint(goodPayload, 3);
		REQUIRE(FromBytes(MakeFile(MakeEmptyElementsSchema(nameHash), goodPayload), readBack) == reflect::BinaryStatus::OK);

		CHECK(readBack.m_Items.size() == 3);
	}

	SUBCASE("nested vectors that are each below the local limit and together above it")
	{
		// The second inner vector alone is exactly the limit; the first one and the outer one are already counted
		// against it, so the read stops after allocating one small element.
		constexpr u64 LOCAL_BYTE_LIMIT = 1ull << 30;
		const u64 setsHash = TypeInfoOf<binary::HoldsKilobyteSets>().m_Fields[0].m_NameHash;
		const u64 itemsHash = TypeInfoOf<binary::HoldsKilobytes>().m_Fields[0].m_NameHash;
		const std::vector<u8> schema = MakeNestedVectorsSchema(setsHash, itemsHash);
		std::vector<u8> payload;
		AppendVarint(payload, 2); // two sets
		AppendVarint(payload, 1);
		AppendVarint(payload, LOCAL_BYTE_LIMIT / sizeof(binary::KilobyteElement));

		binary::HoldsKilobyteSets readBack;
		CHECK(FromBytes(MakeFile(schema, payload), readBack) == reflect::BinaryStatus::MALFORMED);
		REQUIRE(readBack.m_Sets.size() == 2);
		CHECK(readBack.m_Sets[1].m_Items.empty());

		std::vector<u8> goodPayload;
		AppendVarint(goodPayload, 2); // two sets of one element each
		AppendVarint(goodPayload, 1);
		AppendVarint(goodPayload, 1);
		REQUIRE(FromBytes(MakeFile(schema, goodPayload), readBack) == reflect::BinaryStatus::OK);
		REQUIRE(readBack.m_Sets.size() == 2);
		CHECK(readBack.m_Sets[1].m_Items.size() == 1);
	}

	SUBCASE("a struct containing itself by value")
	{
		binary::ListValue readBack;
		CHECK(FromBytes(MakeFile(MakeStructMemberSchema(0), {}), readBack) == reflect::BinaryStatus::MALFORMED);

		CHECK(FromBytes(MakeFile(MakeStructMemberSchema(1), {}), readBack) == reflect::BinaryStatus::OK);
	}
}
