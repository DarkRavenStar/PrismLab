// tools/metagen/src/metagen.h
// metagen: reads META_* tags in C++ headers and @records in .meta table files, writes reflection registration code.
//
// USAGE: see ../README.md. Pipeline per file (independent of every other file): read, hash (content + tool version +
//        options) against the cache manifest, quick memmem for "META_" / "@", tokenize, parse only the tagged
//        declarations, emit <stem>.meta.cpp, write only when the bytes changed. One serial step writes the registry.
// CALLED BY: main.cpp (command line), tests/test_main.cpp (golden, malformed, fuzz), bench/bench.cpp.
// EXTENDING: a new tag is a new branch in ParseHeader (parse_header.cpp) and a new emitter case (emit.cpp); a new
//            runtime variant is a new Variant value and an Emit* function.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace metagen
{
// Bump when the generated output changes for the same input: it is part of every cache key.
constexpr std::string_view TOOL_VERSION = "metagen 1.0.1";

// Which runtime the generated code targets (tools/metagen/COMPARISON.md compares both).
enum class Variant : uint8_t
{
    TABLE,    // (a) plain arrays of field descriptors; types resolved by spelled name when the registry finalizes
    TEMPLATE, // (b) constexpr type lists over member pointers; per-type JSON code expanded by templates
};

struct Attribute
{
    std::string m_Key;   // "component", "ui.drag", "min"
    std::string m_Value; // "" for flags, "0.01f" for `min = 0.01f`
};

enum class ContainerKind : uint8_t
{
    NONE,
    ARRAY,  // T m[N] or std::array<T, N>: m_Count elements in place
    VECTOR, // std::vector<T>
};

struct FieldDeclaration
{
    std::string m_Name;
    std::string m_Type;  // element type as spelled, normalised spacing ("f32", "ns::Vec3")
    std::string m_Count; // array length expression for ContainerKind::ARRAY
    ContainerKind m_Container = ContainerKind::NONE;
    std::vector<Attribute> m_Attributes;
    uint32_t m_Line = 0;
};

struct EnumValueDeclaration
{
    std::string m_Name;
    uint32_t m_Line = 0;
};

enum class DeclarationKind : uint8_t
{
    STRUCT,
    ENUM,
};

struct TypeDeclaration
{
    DeclarationKind m_Kind = DeclarationKind::STRUCT;
    std::string m_Name;       // unqualified
    std::string m_Namespace;  // "a::b" or ""
    std::string m_Underlying; // enums: the explicit underlying type, "" if none
    std::vector<Attribute> m_Attributes;
    std::vector<FieldDeclaration> m_Fields;
    std::vector<EnumValueDeclaration> m_Values;
    uint32_t m_Line = 0;

    std::string QualifiedName() const
    {
        return m_Namespace.empty() ? m_Name : m_Namespace + "::" + m_Name;
    }
};

// .meta table files: `@kind Name { key: value, key: [item, name: type = default], ... }`.
enum class ValueKind : uint8_t
{
    WORD,   // identifier or number as written
    STRING, // "..." without the quotes, escapes kept as written
    LIST,   // [ ... ]
    OBJECT, // { ... }
};

struct Value
{
    ValueKind m_Kind = ValueKind::WORD;
    std::string m_Key;  // "" for positional list items
    std::string m_Text; // WORD and STRING; for `name: type = default` items: m_Key=name, m_Text=type, m_Default
    std::string m_Default;
    std::vector<Value> m_Items; // LIST and OBJECT
};

struct RecordDeclaration
{
    std::string m_Kind; // "node"
    std::string m_Name; // "Mix"
    std::vector<Value> m_Entries;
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
    std::vector<Diagnostic> m_Errors;
};

// True when the text can contain a tag; the warm path for untagged headers ends here (one memchr-driven search).
bool HasHeaderTags(std::string_view text);

// Parses every META_* tag of a C++ header. Errors go to model.m_Errors; parsing continues after an error.
FileModel ParseHeader(std::string_view text);

// Parses a .meta table file.
FileModel ParseTable(std::string_view text);

struct EmitOptions
{
    Variant m_Variant = Variant::TABLE;
    std::string m_Target;      // CMake target name: part of every generated function name
    std::string m_IncludePath; // what the generated file writes in #include "..."
    std::string m_Stem;        // file stem made into an identifier
    std::string m_SourcePath;  // for comments and record source info
};

// Generated <stem>.meta.cpp text for one parsed file.
std::string EmitFile(const FileModel& model, const EmitOptions& options);

// Generated <target>.registry.meta.cpp: one function calling every file's registration function.
std::string EmitRegistry(std::string_view target, const std::vector<std::string>& stems);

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

// Driver: the whole run over a file list (main.cpp parses arguments into this).
struct RunOptions
{
    std::vector<std::string> m_Inputs; // headers (.h/.hpp/...) and .meta files
    std::string m_OutputDirectory;
    std::string m_Target = "metagen";
    std::string m_IncludeRoot; // inputs under this folder are included relative to it; others by absolute path
    std::string m_Depfile;     // written when set: "<stamp>: inputs..."
    std::string m_Stamp;       // touched on every successful run (CMake OUTPUT; the .meta.cpp files are BYPRODUCTS)
    Variant m_Variant = Variant::TABLE;
    unsigned m_Jobs = 0; // 0 = hardware threads
    bool m_UseCache = true;
    bool m_Check = false; // write nothing; exit code 1 when an output would change
    bool m_Verbose = false;
};

struct RunStats
{
    uint32_t m_Files = 0;
    uint32_t m_CacheHits = 0;
    uint32_t m_Parsed = 0;
    uint32_t m_Written = 0;
    uint32_t m_Errors = 0;
    double m_Seconds = 0.0;
};

// Returns 0 on success, 1 when --check found a stale output, 2 on errors (printed to stderr).
int Run(const RunOptions& options, RunStats& stats);
} // namespace metagen
