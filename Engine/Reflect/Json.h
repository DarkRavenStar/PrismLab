// Engine/Reflect/Json.h
// JSON write and read for reflected types (stdlib only, no DOM: the reader parses straight into the object).
//
// USAGE:
//   std::string text;
//   reflect::WriteJson(text, &transform, *reflect::TypeOf<Transform>(registry));
//   reflect::JsonResult r = reflect::ReadJson(text, &transform, *type);
//   if (!r.m_IsOk) { printf("%s at offset %u\n", r.m_Message.c_str(), r.m_Offset); }
// Format: structs are objects keyed by field name, enums are value-name strings (numbers when no name matches),
// arrays and vectors are arrays, floats use the shortest round-trip form. Reading ignores unknown keys and keeps
// the current value of missing ones. TRANSIENT fields are neither written nor read.
// The primitive Writer/Reader functions below are what the template variant's generated fast paths call.
#pragma once

#include <string>
#include <string_view>

#include "Reflect/Registry.h"

namespace reflect
{
	struct JsonOptions
	{
		bool m_UsePrettyPrint = false;
		bool m_UseFastPaths = true; // false forces the generic table walk even when a type has generated fast paths
	};

	struct JsonWriter
	{
		std::string* m_Output;
		JsonOptions m_Options;
		u32 m_Depth = 0;
		bool m_IsFirstItem = true;     // no comma before the next item
		bool m_IsAfterKey = false; // the next value follows a key directly
	};

	struct JsonReader
	{
		std::string_view m_Text;
		size_t m_Position = 0;
		const char* m_Error = nullptr;
		JsonOptions m_Options;
		u32 m_Depth = 0;       // nesting guard: input can nest std::vector<Self> without bound
		std::string m_KeyBuffer; // key buffer reused across calls
	};

	struct JsonResult
	{
		bool m_IsOk = true;
		u32 m_Offset = 0;
		std::string m_Message;
	};

	void WriteJson(std::string& out, const void* object, const TypeInfo& type, const JsonOptions& options = {});
	[[nodiscard]] JsonResult ReadJson(
		std::string_view text,
		void* object,
		const TypeInfo& type,
		const JsonOptions& options = {}
	);

// Writer primitives.
	void BeginJsonObject(JsonWriter& writer);
	void EndJsonObject(JsonWriter& writer);
	void BeginJsonArray(JsonWriter& writer);
	void EndJsonArray(JsonWriter& writer);
	void WriteJsonKey(JsonWriter& writer, std::string_view key);
	void WriteJsonBool(JsonWriter& writer, bool value);
	void WriteJsonI64(JsonWriter& writer, i64 value);
	void WriteJsonU64(JsonWriter& writer, u64 value);
	void WriteJsonF32(JsonWriter& writer, f32 value);
	void WriteJsonF64(JsonWriter& writer, f64 value);
	void WriteJsonString(JsonWriter& writer, std::string_view value);
// One element of `type` at `value` (any kind; structs use their fast path when present and allowed).
	void WriteJsonValue(JsonWriter& writer, const void* value, const TypeInfo& type);
// One field of a struct (containers included); `object` is the struct's address.
	void WriteJsonField(JsonWriter& writer, const void* object, const FieldInfo& field);

// Reader primitives; each returns false and sets reader.m_Error on failure.
	bool SkipJsonWhitespace(JsonReader& reader); // false at end of text
	bool ExpectJsonCharacter(JsonReader& reader, char character);
	bool PeekJsonCharacter(JsonReader& reader, char c); // skips space; true when the next character is c (not consumed)
	bool ReadJsonKey(JsonReader& reader, std::string& key); // "key" ':'
	bool ReadJsonString(JsonReader& reader, std::string& value);
	bool ReadJsonBool(JsonReader& reader, bool& value);
	bool ReadJsonI64(JsonReader& reader, i64& value);
	bool ReadJsonU64(JsonReader& reader, u64& value);
	bool ReadJsonF32(JsonReader& reader, f32& value); // fails for a finite number outside the f32 range
	bool ReadJsonF64(JsonReader& reader, f64& value); // fails for a number outside the f64 range
	bool SkipJsonValue(JsonReader& reader);
	// After '{' or a member: true and consumes ',' when another member follows; false and consumes '}' at the end.
	bool AdvanceToNextJsonMember(JsonReader& reader, bool isFirstMember);
	bool ReadJsonValue(JsonReader& reader, void* value, const TypeInfo& type);
	bool ReadJsonField(JsonReader& reader, void* object, const FieldInfo& field);
} // namespace reflect
