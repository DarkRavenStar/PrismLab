// Source/Reflect/Binary.h
// Binary write and read for reflected types, driven by the same TypeInfo / FieldInfo tables as Reflect/JSON.h.
//
// Plain records and free functions; errors are returned as values and nothing throws on bad input.
//
// USAGE:
//   core::Array<u8> bytes(allocator);
//   reflect::WriteBinary(bytes, &scene, *reflect::TypeOf<Scene>(registry), { .m_DocumentVersion = 3 }, scratch);
//   reflect::BinaryReadResult result = reflect::ReadBinary(core::AsSpan(bytes), &scene, *type, scratch);
//   if (result.m_Status != reflect::BinaryStatus::OK) { log(reflect::GetBinaryStatusName(result.m_Status), result.m_Offset); }
//
// Format (little-endian, details in Docs/Modules/Reflect.md):
//   - A 32-byte header.
//   - A schema block describing every struct and enum in the file once.
//   - Then the values packed in schema order with no per-value tags.
//
// Schema changes:
//   - Like JSON, the reader matches fields by name (a 64-bit name hash), so fields may be added, removed or reordered.
//   - Unknown fields are skipped, missing fields keep their current value.
//   - TRANSIENT fields are neither written nor read.
//
// Types:
//   - Compatible number types convert with a range check.
//   - Enums match by value name.
//   - A fixed array and a vector can replace each other.
//   - A change JSON would also refuse (a string that became a number) is TYPE_MISMATCH.
//
// Errors: the object may be partly modified when reading fails.

#pragma once

#include <span>

#include "Core/Allocator.h"
#include "Core/Array.h"
#include "Core/BasicTypes.h"
#include "Reflect/Registry.h"

namespace reflect
{
	// "PRBN" as a little-endian u32: the first four bytes of a file.
	inline constexpr u32 BINARY_MAGIC = 0x4E425250;
	// Version of the container layout itself. The caller's own schema version is BinaryWriteOptions::m_DocumentVersion.
	inline constexpr u16 BINARY_FORMAT_VERSION = 1;
	inline constexpr u32 BINARY_HEADER_BYTES = 32;

	enum class BinaryStatus : u8
	{
		OK,
		OUT_OF_MEMORY,
		BAD_MAGIC, // not a file of this format
		UNSUPPORTED_FORMAT_VERSION, // written by a newer container layout
		TRUNCATED, // the data ends before what the header or schema promises
		MALFORMED, // an inconsistent schema, a bad length or trailing bytes
		TYPE_MISMATCH, // a field changed to a kind that cannot be converted
		VALUE_OUT_OF_RANGE, // a stored number does not fit the field's current type
		UNKNOWN_ENUM_VALUE, // the stored enum value's name no longer exists
		NESTING_TOO_DEEP,
		UNRESOLVED_TYPE, // a field of the type has no resolved element type: FinalizeRegistry was not run or failed
	};

	// Returns static storage; unrecognized values produce "UNKNOWN".
	const char* GetBinaryStatusName(BinaryStatus status);

	struct BinaryHeader
	{
		u16 m_FormatVersion = 0;
		u32 m_DocumentVersion = 0;
		u32 m_SchemaBytes = 0;
		// TypeInfo::m_Id of the written root; informational, a renamed root still reads
		u64 m_RootTypeId = 0;
		u64 m_PayloadBytes = 0;
	};

	struct BinaryWriteOptions
	{
		// stored in the header; the application's own version number for its documents
		u32 m_DocumentVersion = 0;
	};

	struct BinaryReadResult
	{
		BinaryStatus m_Status = BinaryStatus::OK;
		u64 m_Offset = 0; // byte offset of the failure, or of the end of the data on success
		u32 m_DocumentVersion = 0;
	};

	// Replaces the contents of `output`, which grows through its own allocator; on any failure `output` is empty.
	// `scratch` holds the temporary type lists.
	[[nodiscard]] BinaryStatus WriteBinary
	(
		core::Array<u8>& output,
		const void* object,
		const TypeInfo& type,
		const BinaryWriteOptions& options,
		core::Allocator scratch
	);

	// Reads and checks only the header, so a caller can branch on the version before reading anything else.
	[[nodiscard]] BinaryStatus ReadBinaryHeader(std::span<const u8> bytes, BinaryHeader& header);

	// Reads into `object`, which must be a constructed object of `type`. `scratch` holds the parsed schema.
	[[nodiscard]] BinaryReadResult ReadBinary
	(
		std::span<const u8> bytes,
		void* object,
		const TypeInfo& type,
		core::Allocator scratch
	);
} // namespace reflect
