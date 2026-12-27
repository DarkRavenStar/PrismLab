// Source/Reflect/JSON.h
// JSON write and read for reflected types (stdlib only, no DOM: the reader parses straight into the object).
//
// USAGE:
//   std::string text;
//   reflect::WriteJSON(text, &transform, *reflect::TypeOf<Transform>(registry));
//   reflect::JSONResult r = reflect::ReadJSON(text, &transform, *type);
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
	struct JSONOptions
	{
		bool m_UsePrettyPrint = false;
		// Reading: a vector with more elements is an error, found before memory is reserved for them.
		u64 m_MaximumElementCount = UINT64_MAX;
	};

	struct JSONReader
	{
		std::string_view m_Text;
		size_t m_Position = 0;
		const char* m_Error = nullptr;
		JSONOptions m_Options;
		u32 m_Depth = 0; // nesting guard: input can nest std::vector<Self> without bound
		std::string m_KeyBuffer; // key buffer reused across calls
	};

	struct JSONResult
	{
		bool m_IsOk = true;
		u32 m_Offset = 0;
		std::string m_Message;
	};

	// Replaces the output; non-finite floating-point values are written as null.
	void WriteJSON(std::string& out, const void* object, const TypeInfo& type, const JSONOptions& options = {});

	// On failure, the object may be partially modified; the result contains an error and the byte position truncated to u32.
	[[nodiscard]] JSONResult ReadJSON
	(
		std::string_view text,
		void* object,
		const TypeInfo& type,
		const JSONOptions& options = {}
	);

	// Skips whitespace and consumes the character; on mismatch, records an error and returns false.
	bool ExpectJSONCharacter(JSONReader& reader, char character);

	// skips space; true when the next character is c (not consumed)
	bool PeekJSONCharacter(JSONReader& reader, char c);

	bool ReadJSONKey(JSONReader& reader, std::string& key); // "key" ':'

	// Consumes one value, including nested arrays and objects; returns false and records an error on failure.
	bool SkipJSONValue(JSONReader& reader);

	// Returns false at the consumed closing brace or on error; check reader.m_Error to distinguish them.
	bool AdvanceToNextJSONMember(JSONReader& reader, bool isFirstMember);
} // namespace reflect
