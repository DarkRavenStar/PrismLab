// engine/reflect/include/reflect/json.h
// JSON write and read for reflected types (stdlib only, no DOM: the reader parses straight into the object).
//
// USAGE:
//   std::string text;
//   reflect::WriteJson(text, &transform, *reflect::TypeOf<Transform>(registry));
//   reflect::JsonResult r = reflect::ReadJson(text, &transform, *type);
//   if (!r.m_Ok) { printf("%s at offset %u\n", r.m_Message.c_str(), r.m_Offset); }
// Format: structs are objects keyed by field name, enums are value-name strings (numbers when no name matches),
// arrays and vectors are arrays, floats use the shortest round-trip form. Reading ignores unknown keys and keeps
// the current value of missing ones. TRANSIENT fields are neither written nor read.
// The primitive Writer/Reader functions below are what the template variant's generated fast paths call.
#pragma once

#include <string>
#include <string_view>

#include <reflect/reflect.h>

namespace reflect
{
struct JsonOptions
{
    bool m_Pretty = false;
    bool m_UseFastPaths = true; // false forces the generic table walk even when a type has generated fast paths
};

struct JsonWriter
{
    std::string* m_Out;
    JsonOptions m_Options;
    u32 m_Depth = 0;
    bool m_First = true;     // no comma before the next item
    bool m_AfterKey = false; // the next value follows a key directly
};

struct JsonReader
{
    std::string_view m_Text;
    size_t m_Pos = 0;
    const char* m_Error = nullptr;
    JsonOptions m_Options;
    u32 m_Depth = 0;       // nesting guard: input can nest std::vector<Self> without bound
    std::string m_Scratch; // key buffer reused across calls
};

struct JsonResult
{
    bool m_Ok = true;
    u32 m_Offset = 0;
    std::string m_Message;
};

void WriteJson(std::string& out, const void* object, const TypeInfo& type, const JsonOptions& options = {});
JsonResult ReadJson(std::string_view text, void* object, const TypeInfo& type, const JsonOptions& options = {});

// Writer primitives.
void JsonBeginObject(JsonWriter& writer);
void JsonEndObject(JsonWriter& writer);
void JsonBeginArray(JsonWriter& writer);
void JsonEndArray(JsonWriter& writer);
void JsonKey(JsonWriter& writer, std::string_view key);
void JsonBool(JsonWriter& writer, bool value);
void JsonInt(JsonWriter& writer, i64 value);
void JsonUInt(JsonWriter& writer, u64 value);
void JsonF32(JsonWriter& writer, f32 value);
void JsonF64(JsonWriter& writer, f64 value);
void JsonString(JsonWriter& writer, std::string_view value);
// One element of `type` at `value` (any kind; structs use their fast path when present and allowed).
void JsonWriteValue(JsonWriter& writer, const void* value, const TypeInfo& type);
// One field of a struct (containers included); `object` is the struct's address.
void JsonWriteField(JsonWriter& writer, const void* object, const FieldInfo& field);

// Reader primitives; each returns false and sets reader.m_Error on failure.
bool JsonSkipSpace(JsonReader& reader); // false at end of text
bool JsonExpect(JsonReader& reader, char c);
bool JsonPeek(JsonReader& reader, char c); // skips space; true when the next character is c (not consumed)
bool JsonReadKey(JsonReader& reader, std::string& key); // "key" ':'
bool JsonReadString(JsonReader& reader, std::string& value);
bool JsonReadBool(JsonReader& reader, bool& value);
bool JsonReadI64(JsonReader& reader, i64& value);
bool JsonReadU64(JsonReader& reader, u64& value);
bool JsonReadF64(JsonReader& reader, f64& value);
bool JsonSkipValue(JsonReader& reader);
// After '{' or a member: true and consumes ',' when another member follows; false and consumes '}' at the end.
bool JsonNextMember(JsonReader& reader, bool first);
bool JsonReadValue(JsonReader& reader, void* value, const TypeInfo& type);
bool JsonReadField(JsonReader& reader, void* object, const FieldInfo& field);
} // namespace reflect
