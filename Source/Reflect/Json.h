// Source/Reflect/Json.h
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

#pragma once

#include <string>
#include <string_view>

#include "Reflect/Registry.h"

namespace reflect
{
	struct JsonOptions
	{
		bool m_UsePrettyPrint = false;
	};

	struct JsonReader
	{
		std::string_view m_Text;
		size_t m_Position = 0;
		const char* m_Error = nullptr;
		JsonOptions m_Options;
		u32 m_Depth = 0; // nesting guard: input can nest std::vector<Self> without bound
		std::string m_KeyBuffer; // key buffer reused across calls
	};

	struct JsonResult
	{
		bool m_IsOk = true;
		u32 m_Offset = 0;
		std::string m_Message;
	};

	void WriteJson
	(
		std::string& out,
		const void* object,
		const TypeInfo& type,
		const JsonOptions& options = {}
	);

	[[nodiscard]] JsonResult ReadJson
	(
		std::string_view text,
		void* object,
		const TypeInfo& type,
		const JsonOptions& options = {}
	);

	bool ExpectJsonCharacter(JsonReader& reader, char character);

	// skips space; true when the next character is c (not consumed)
	bool PeekJsonCharacter(JsonReader& reader, char c);

	bool ReadJsonKey(JsonReader& reader, std::string& key); // "key" ':'

	bool SkipJsonValue(JsonReader& reader);

	bool AdvanceToNextJsonMember(JsonReader& reader, bool isFirstMember);
} // namespace reflect
