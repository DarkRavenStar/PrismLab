// tools/metagen/src/Metagen.h
// Guide: docs/learn/03-metagen-and-reflection.md
// metagen: reads META_* macro tags and //[[meta::...]] comment tags in C++ headers and @records in .meta table files, writes reflection registration code.
//
// USAGE: see ../README.md. Pipeline per file (independent of every other file): read, hash (content + tool version +
//        options) against the cache manifest, quick memmem for "META_" / "@", tokenize, parse only the tagged
//        declarations, emit <stem>.meta.cpp, write only when the bytes changed. One serial step writes the registry.
// CALLED BY: Main.cpp (command line), tests/TestMain.cpp (golden, malformed, fuzz), bench/Bench.cpp.
// EXTENDING: a new tag is a new branch in ParseHeader (ParseHeader.cpp) and a new emitter case (Emit.cpp); a new
//            runtime variant is a new RuntimeVariant value and an Emit* function.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace metagen
{
	// Bump when the generated output changes for the same input: it is part of every cache key.
	constexpr std::string_view TOOL_VERSION = "metagen 1.7.0"; // 1.7.0: typed record tables (@schema, TypedRecords.cpp)
	// 1.6.0: --hlsl-header (every .Hlsl struct as one shader include), .HlslStructured, the cache keeps HlslSource
	// 1.3.0: reflect::TypeKind -> TypeCode, ContainerKind -> ContainerType, ValueKind -> MetaValueType

	// Which runtime the generated code targets (tools/metagen/RUNTIME_VARIANTS.md compares both).
	enum class RuntimeVariant : uint8_t
	{
		TABLE, // (a) plain arrays of field descriptors; types resolved by spelled name when the registry finalizes
		TEMPLATE, // (b) constexpr type lists over member pointers; per-type JSON code expanded by templates
	};

	struct Attribute
	{
		std::string m_Key; // "component", "ui.drag", "min"
		std::string m_Value; // "" for flags, "0.01f" for `min = 0.01f`
	};

	// A `//[[meta::property[.Serialize = true]]]` comment tag, kept for the generated type check: the designators must be
	// fields of the real struct `meta::<Type>` (Reflect/MetaTags.h), so a misspelled name or a wrong value type is a compile
	// error in the generated file. m_Key is the designator without its dot, m_Value the value as written.
	struct TagCheck
	{
		std::string m_Type; // "Property", "Struct" or "Enum": the struct in namespace meta
		std::vector<Attribute> m_Designators;
		uint32_t m_Line = 0;
	};

	enum class ContainerType : uint8_t
	{
		NONE,
		ARRAY, // T m[N] or std::array<T, N>: m_Count elements in place
		VECTOR, // std::vector<T>
	};

	struct FieldDeclaration
	{
		std::string m_Name;
		std::string m_Type; // element type as spelled, normalised spacing ("f32", "ns::Vec3")
		std::string m_CountExpression; // array length expression for ContainerType::ARRAY
		ContainerType m_ContainerType = ContainerType::NONE;
		std::vector<Attribute> m_Attributes;
		std::vector<TagCheck> m_TagChecks; // from comment tags
		int64_t m_HlslOffset =
			-1; // byte offset in the HLSL constant buffer layout; -1 when the struct is not an Hlsl struct
		uint32_t m_Line = 0;
	};

	struct EnumeratorDeclaration
	{
		std::string m_Name;
		uint32_t m_Line = 0;
	};

	enum class DeclarationType : uint8_t
	{
		STRUCT,
		ENUM,
	};

	struct TypeDeclaration
	{
		DeclarationType m_RecordType = DeclarationType::STRUCT;
		std::string m_Name; // unqualified
		std::string m_Namespace; // "a::b" or ""
		std::string m_UnderlyingType; // enums: the explicit underlying type, "" if none
		std::vector<Attribute> m_Attributes;
		std::vector<TagCheck> m_TagChecks; // from comment tags
		uint32_t m_HlslSize =
			0; // size of the HLSL constant buffer struct in bytes (a multiple of 16); 0: not an Hlsl struct
		std::vector<FieldDeclaration> m_Fields;
		std::vector<EnumeratorDeclaration> m_Enumerators;
		uint32_t m_Line = 0;

		std::string QualifiedName() const
		{
			return m_Namespace.empty() ? m_Name : m_Namespace + "::" + m_Name;
		}
	};

	// .meta table files: `@kind Name { key: value, key: [item, name: type = default], ... }`.
	enum class MetaValueType : uint8_t
	{
		WORD, // identifier or number as written
		STRING, // "..." without the quotes, escapes kept as written
		LIST, // [ ... ]
		OBJECT, // { ... }
	};

	struct TableValue
	{
		MetaValueType m_Type = MetaValueType::WORD;
		std::string m_Key; // "" for positional list items
		std::string m_Text; // WORD and STRING; for `name: type = default` items: m_Key=name, m_Text=type, m_Default
		std::string m_Default;
		std::vector<TableValue> m_Items; // LIST and OBJECT
	};

	struct RecordDeclaration
	{
		std::string m_Type; // "node"
		std::string m_Name; // "Mix"
		std::vector<TableValue> m_Entries;
		uint32_t m_Line = 0;
	};

	struct Diagnostic
	{
		uint32_t m_Line = 0;
		uint32_t m_Column = 0;
		std::string m_Message;
	};

	struct FileModel
	{
		std::vector<TypeDeclaration> m_Types;
		std::vector<RecordDeclaration> m_Records;
		std::vector<Diagnostic> m_Diagnostics;
	};

	// True when the text can contain a tag; the warm path for untagged headers ends here (one memchr-driven search).
	bool HasHeaderTags(std::string_view text);

	// Parses every META_* tag of a C++ header. Errors go to model.m_Errors; parsing continues after an error.
	FileModel ParseHeader(std::string_view text);

	// Parses a .meta table file.
	FileModel ParseTable(std::string_view text);

	// Typed record tables (TypedRecords.cpp): `@schema <kind> { ... }` makes the records of that kind rows of a C++ struct.
	void ValidateRecordSchemas(FileModel& model); // raises a diagnostic per record that does not fit its schema
	bool IsTypedRecord(const FileModel& model, const RecordDeclaration& record); // schemas and records with a schema

	struct TypedTableRegistration
	{
		std::string m_Kind;
		std::string m_Table; // the generated array's name
		uint32_t m_Count = 0;
		std::string m_RowType;
	};

	struct TypedRecordEmit
	{
		std::string m_Includes; // #include lines of the schemas' headers
		std::string m_Tables; // list arrays and row arrays, for the anonymous namespace
		std::vector<TypedTableRegistration> m_Registrations;
	};
	TypedRecordEmit EmitTypedRecords(const FileModel& model, const std::string& stem, const std::string& sourcePath);

	struct EmitOptions
	{
		RuntimeVariant m_Variant = RuntimeVariant::TABLE;
		std::string m_Target; // CMake target name: part of every generated function name
		std::string m_IncludePath; // what the generated file writes in #include "..."
		std::string m_Stem; // file stem made into an identifier
		std::string m_SourcePath; // for comments and record source info
	};

	// Generated <stem>.meta.cpp text for one parsed file.
	std::string EmitFile(const FileModel& model, const EmitOptions& options);

	// Generated <target>.registry.meta.cpp: one function calling every file's registration function.
	std::string EmitRegistry(std::string_view target, const std::vector<std::string>& stems);

	// One .Hlsl struct for the shader include: its qualified C++ name and the generated HLSL text (the HlslSource attribute).
	struct HlslStruct
	{
		std::string m_QualifiedName;
		std::string m_Source;
	};
	// The text of the file written for --hlsl-header: every struct, sorted by qualified name, each after a comment naming its C++ type.
	std::string EmitHlslHeader(std::string_view target, const std::vector<HlslStruct>& structs);

	// "my-file.v2" -> "my_file_v2" (stable: used in function names).
	std::string MakeIdentifier(std::string_view text);

	// 64-bit FNV-1a (same as core::Fnv1a64, kept here so the tool has no engine dependency).
	constexpr uint64_t Fnv1a64(std::string_view text, uint64_t hash = 0xcbf29ce484222325ull)
	{
		for (char c : text)
		{
			hash = (hash ^ static_cast<uint8_t>(c)) * 0x00000100000001b3ull;
		}
		return hash;
	}

	// Fast 64-bit content hash for the cache (8 bytes per step; not FNV, which is one byte per step).
	uint64_t HashBytes(const void* data, size_t size, uint64_t seed);

	// Driver: the whole run over a file list (Main.cpp parses arguments into this).
	struct RunOptions
	{
		std::vector<std::string> m_Inputs; // headers (.h/.hpp/...) and .meta files
		std::string m_OutputDirectory;
		std::string m_Target = "metagen";
		std::string m_IncludeRoot; // inputs under this folder are included relative to it; others by absolute path
		std::string m_Depfile; // written when set: "<stamp>: inputs..."
		std::string m_Stamp; // touched on every successful run (CMake OUTPUT; the .meta.cpp files are BYPRODUCTS)
		RuntimeVariant m_Variant = RuntimeVariant::TABLE;
		unsigned m_JobCount = 0; // 0 = hardware threads
		bool m_UseCache = true;
		bool m_IsCheckOnly = false; // write nothing; exit code 1 when an output would change
		std::string
			m_HlslHeader; // --hlsl-header: when set, every .Hlsl struct of the inputs is written there as HLSL (a shader include)
		bool m_IsVerbose = false;
		// --expect-output <input> <file> (repeatable): the output names the build system declared. Metagen is the authority on names; a
		// run whose names differ fails before it writes anything.
		std::vector<std::pair<std::string, std::string>> m_ExpectedOutputs;
	};

	struct RunStats
	{
		uint32_t m_FileCount = 0;
		uint32_t m_CacheHits = 0;
		uint32_t m_ParsedCount = 0;
		uint32_t m_WrittenCount = 0;
		uint32_t m_Errors = 0;
		double m_Seconds = 0.0;
	};

	// Returns 0 on success, 1 when --check found a stale output, 2 on errors (printed to stderr).
	int Run(const RunOptions& options, RunStats& stats);

	// --list-outputs: prints "<input>\t<output file>" for every file a run with these options would write per input.
	int ListOutputs(const RunOptions& options, std::FILE* to);
} // namespace metagen
