// tools/metagen/src/Metagen.h
// Guide: docs/learn/03-metagen-and-reflection.md
// metagen: reads META_* macro tags and //[[meta::...]] comment tags in C++ headers and @records in .meta table files, writes reflection registration code.
//
// USAGE: see ../README.md. Pipeline per file (independent of every other file): read, hash (content + tool version +
//        options) against the cache manifest, quick memmem for "META_" / "@", tokenize, parse only the tagged
//        declarations, emit <stem>.meta.cpp, write only when the bytes changed. One serial step writes the registry.
// CALLED BY: Main.cpp (command line), tests/test_main.cpp (golden, malformed, fuzz), bench/bench.cpp.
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
constexpr std::string_view TOOL_VERSION = "metagen 1.7.0";  // 1.7.0: typed record tables (@schema, TypedRecords.cpp)
// 1.6.0: --hlsl-header (every .Hlsl struct as one shader include), .HlslStructured, the cache keeps HlslSource
// 1.5.0: ENTITIES_COMPONENT() / ENTITIES_TAG() / ENTITIES_SINGLETON() markers, <stem>.category.inl
// 1.4.0: entities::ComponentRow::m_LayoutHash (LAYOUT_HASH_<id>)
// 1.3.0: reflect::TypeKind -> TypeCode, ContainerKind -> ContainerType, ValueKind -> MetaValueType

// Which runtime the generated code targets (tools/metagen/RUNTIME_VARIANTS.md compares both).
enum class RuntimeVariant : uint8_t
{
    TABLE,    // (a) plain arrays of field descriptors; types resolved by spelled name when the registry finalizes
    TEMPLATE, // (b) constexpr type lists over member pointers; per-type JSON code expanded by templates
};

struct Attribute
{
    std::string m_Key;   // "component", "ui.drag", "min"
    std::string m_Value; // "" for flags, "0.01f" for `min = 0.01f`
};

// A `//[[meta::property[.Serialize = true]]]` comment tag, kept for the generated type check: the designators must be
// fields of the real struct `meta::<Type>` (reflect/MetaTags.h), so a misspelled name or a wrong value type is a compile
// error in the generated file. m_Key is the designator without its dot, m_Value the value as written.
struct TagCheck
{
    std::string m_Type;  // "Property", "Struct" or "Enum": the struct in namespace meta
    std::vector<Attribute> m_Designators;
    uint32_t m_Line = 0;
};

enum class ContainerType : uint8_t
{
    NONE,
    ARRAY,  // T m[N] or std::array<T, N>: m_Count elements in place
    VECTOR, // std::vector<T>
};

struct FieldDeclaration
{
    std::string m_Name;
    std::string m_Type;  // element type as spelled, normalised spacing ("f32", "ns::Vec3")
    std::string m_CountExpression; // array length expression for ContainerType::ARRAY
    ContainerType m_ContainerType = ContainerType::NONE;
    std::vector<Attribute> m_Attributes;
    std::vector<TagCheck> m_TagChecks;  // from comment tags
    int64_t m_HlslOffset = -1;  // byte offset in the HLSL constant buffer layout; -1 when the struct is not an Hlsl struct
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
    std::string m_Name;       // unqualified
    std::string m_Namespace;  // "a::b" or ""
    std::string m_UnderlyingType; // enums: the explicit underlying type, "" if none
    std::vector<Attribute> m_Attributes;
    std::vector<TagCheck> m_TagChecks;  // from comment tags
    // The entity store marker above the struct (engine/entities/ComponentCategory.h): "" when there is none, else "DATA"
    // (ENTITIES_COMPONENT), "TAG" (ENTITIES_TAG) or "SINGLETON" (ENTITIES_SINGLETON), the name of the entities::ComponentCategory value.
    std::string m_EntityCategory;
    uint32_t m_HlslSize = 0;  // size of the HLSL constant buffer struct in bytes (a multiple of 16); 0: not an Hlsl struct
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
    WORD,   // identifier or number as written
    STRING, // "..." without the quotes, escapes kept as written
    LIST,   // [ ... ]
    OBJECT, // { ... }
};

struct TableValue
{
    MetaValueType m_Type = MetaValueType::WORD;
    std::string m_Key;  // "" for positional list items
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

// entity store systems: a free function tagged //[[meta::system[.Stage = ..., ...]]] (SYSTEMS inputs only, see EmitSystemsFile).
// The parser records each parameter's kind from its spelling and keeps the type text; it does not look inside an
// Access<...>: the compiler turns the declared types into rows (entities::Definition::ComponentRows(), engine/entities/Access.h).
enum class SystemParamType : uint8_t
{
    ENTITY,         // entities::Entity<D>: the iterated row, one call per entity
    QUERY,          // entities::Query<D>
    ARCHETYPE_VIEW, // entities::ArchetypeView<D>: one call per chunk
    CHUNK_COLUMNS,  // entities::ChunkColumns<D>: one call per chunk, span form
    WORLD_VIEW,     // entities::WorldView<D>
    COMMANDS,       // entities::Commands
    SINGLETON,       // R& (write) or const R& (read): a world singleton
    ACCESS_STRUCT,   // const <System>Row&: the struct metagen generates from .AccessStruct = true (one call per row)
};

struct SystemParam
{
    SystemParamType m_Type = SystemParamType::SINGLETON;
    std::string m_TypeText;  // the type as written, without const and &: "entities::Entity<entities::Access<entities::Write<Position>>>"
    bool m_IsWrite = false;  // SINGLETON: R& rather than const R&
};

// One entry of an access-struct system (.AccessStruct = true): `.Write = { PositionComponent }` gives { "Write",
// "PositionComponent", "Position" }, the member `row.Write.Position`. m_List is the designator: Read, Write, Has, Without,
// OptRead, OptWrite, OptHas, Add, Remove, ReadSingleton or WriteSingleton; `.Destroy = true` gives { "Destroy", "", "" }.
struct SystemAccessEntry
{
    std::string m_List;
    std::string m_Type;    // as written, resolved in the system's namespace
    std::string m_Member;  // the member of its group in <System>Row: the type's last name without its suffix; "" for Has / Without / Destroy
};

struct SystemDeclaration
{
    std::string m_Name;       // unqualified function name
    std::string m_Namespace;  // named namespaces only ("scene"); an anonymous namespace adds nothing
    std::vector<Attribute> m_Designators;  // .Stage = "Update" -> { "Stage", "\"Update\"" }, values as written
    std::vector<SystemParam> m_Params;
    std::vector<SystemAccessEntry> m_AccessEntries;  // .AccessStruct = true: the lists, in designator order
    uint32_t m_Line = 0;

    bool IsAccessStruct() const
    {
        return !m_Params.empty() && m_Params[0].m_Type == SystemParamType::ACCESS_STRUCT;
    }

    std::string QualifiedName() const
    {
        return m_Namespace.empty() ? m_Name : m_Namespace + "::" + m_Name;
    }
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
    std::vector<SystemDeclaration> m_Systems;
    std::vector<Diagnostic> m_Diagnostics;
};

// True when the text can contain a tag; the warm path for untagged headers ends here (one memchr-driven search).
bool HasHeaderTags(std::string_view text);

// Parses every META_* tag of a C++ header. Errors go to model.m_Errors; parsing continues after an error.
FileModel ParseHeader(std::string_view text);

// Parses a .meta table file.
FileModel ParseTable(std::string_view text);

// Typed record tables (TypedRecords.cpp): `@schema <kind> { ... }` makes the records of that kind rows of a C++ struct.
void ValidateRecordSchemas(FileModel& model);  // raises a diagnostic per record that does not fit its schema
bool IsTypedRecord(const FileModel& model, const RecordDeclaration& record);  // schemas and records with a schema

struct TypedTableRegistration
{
    std::string m_Kind;
    std::string m_Table;  // the generated array's name
    uint32_t m_Count = 0;
    std::string m_RowType;
};

struct TypedRecordEmit
{
    std::string m_Includes;  // #include lines of the schemas' headers
    std::string m_Tables;  // list arrays and row arrays, for the anonymous namespace
    std::vector<TypedTableRegistration> m_Registrations;
};
TypedRecordEmit EmitTypedRecords(const FileModel& model, const std::string& stem, const std::string& sourcePath);

struct EmitOptions
{
    RuntimeVariant m_Variant = RuntimeVariant::TABLE;
    std::string m_Target;      // CMake target name: part of every generated function name
    std::string m_IncludePath; // what the generated file writes in #include "..."
    std::string m_Stem;        // file stem made into an identifier
    std::string m_SourcePath;  // for comments and record source info
    bool m_EmitComponents = false;  // --components: entity store component rows (engine/entities/ComponentRow.h) for marked components
};

// Generated <stem>.meta.cpp text for one parsed file.
std::string EmitFile(const FileModel& model, const EmitOptions& options);

// Generated <stem>.access.inl text for one SYSTEMS file: the <System>Row struct of every system tagged
// .AccessStruct = true, with a static_assert on the category of each listed type. The file includes it before its systems.
// Written for every SYSTEMS file, also without such systems, so CMake knows the name.
std::string EmitAccessFile(const FileModel& model, const EmitOptions& options);

// Generated <include path>.category.inl text for one header of a COMPONENTS run: the entities::COMPONENT_CATEGORY constant
// of every marked type and a static_assert that it is an aggregate (created as T{ .member = value }). The header
// includes it as its last line. Written for every header of the run, also without markers, so CMake knows the name.
std::string EmitCategoryFile(const FileModel& model, const EmitOptions& options);

// Generated <stem>.systems.inl for a SYSTEMS input: per tagged system a chunk function, a RawParam table and an
// AddSystemRaw call, and MetaRegisterSystemsFile_<target>_<stem>(entities::Schedule&) registering them in file order.
// The input .cpp includes it at its end, so the chunk functions call the systems directly (inlined, file-local systems work).
std::string EmitSystemsFile(const FileModel& model, const EmitOptions& options);

// Generated <target>.registry.meta.cpp: one function calling every file's registration function, and with
// `emitComponents` also MetaRegisterComponents_<target>(entities::World&) calling every file's component rows, and with
// `systemStems` also MetaRegisterSystems_<target>(entities::Schedule&) calling every systems file's function in order.
std::string EmitRegistry(
    std::string_view target,
    const std::vector<std::string>& stems,
    bool emitComponents = false,
    const std::vector<std::string>& systemStems = {}
);

// One component of a target, for the debugger view of a COMPONENTS run.
struct ComponentName
{
    std::string m_QualifiedName;
    uint32_t m_Id = 0;
};

// Generated <target>.components.natvis: the Visual Studio view of entities::Archetype with one typed array per component
// column of this target's components (the column's id picks the type).
std::string EmitComponentNatvis(std::string_view target, const std::vector<ComponentName>& components);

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

// 32-bit FNV-1a (same as core::Fnv1a32): the entity store component id of a qualified name (engine/entities/ComponentRow.h).
constexpr uint32_t Fnv1a32(std::string_view text, uint32_t hash = 0x811c9dc5u)
{
    for (char c : text)
    {
        hash = (hash ^ static_cast<uint8_t>(c)) * 0x01000193u;
    }
    return hash;
}

// True for a struct marked ENTITIES_COMPONENT() or ENTITIES_TAG(): in a COMPONENTS run it gets an entity store component row.
// ENTITIES_SINGLETON() types get only their category constant (a singleton has no row).
bool IsComponent(const TypeDeclaration& type);

// The naming rule of entity store types (engine/entities/README.md, "Components"): the marker is the truth and the name carries the
// category as a suffix, ...Component for ENTITIES_COMPONENT(), ...Tag for ENTITIES_TAG(), ...Singleton for ENTITIES_SINGLETON().
// Returns "" when `type` follows it, else the warning text; the driver prints it as `path:line:1: warning:` and the run
// still succeeds.
std::string ComponentSuffixWarning(const TypeDeclaration& type);

// True for a type whose only tag is an entity store marker without designators (ENTITIES_COMPONENT(), not ENTITIES_COMPONENT(.Inspect =
// true)): it gets its category constant and, as a component, a row, but no reflection table (its field types need not
// be reflected).
bool IsMarkerOnly(const TypeDeclaration& type);

// Fast 64-bit content hash for the cache (8 bytes per step; not FNV, which is one byte per step).
uint64_t HashBytes(const void* data, size_t size, uint64_t seed);

// Driver: the whole run over a file list (Main.cpp parses arguments into this).
struct RunOptions
{
    std::vector<std::string> m_Inputs; // headers (.h/.hpp/...) and .meta files
    std::vector<std::string> m_SystemInputs; // --systems: files with //[[meta::system]] tags (usually the .cpp defining them)
    std::string m_OutputDirectory;
    std::string m_Target = "metagen";
    std::string m_IncludeRoot; // inputs under this folder are included relative to it; others by absolute path
    std::string m_Depfile;     // written when set: "<stamp>: inputs..."
    std::string m_Stamp;       // touched on every successful run (CMake OUTPUT; the .meta.cpp files are BYPRODUCTS)
    RuntimeVariant m_Variant = RuntimeVariant::TABLE;
    unsigned m_JobCount = 0; // 0 = hardware threads
    bool m_UseCache = true;
    bool m_IsCheckOnly = false; // write nothing; exit code 1 when an output would change
    bool m_EmitComponents = false; // --components: entity store component rows and <target>.components.natvis
    std::string m_HlslHeader;      // --hlsl-header: when set, every .Hlsl struct of the inputs is written there as HLSL (a shader include)
    bool m_IsVerbose = false;
    // --expect-output <input> <file> (repeatable): the output names the build system declared. Metagen is the authority on names; a
    // run whose names differ fails before it writes anything.
    std::vector<std::pair<std::string, std::string>> m_ExpectedOutputs;
};

// --lint-components (LintComponents.cpp): entity store components are created only as designated values handed to a creation call.
struct MarkedType
{
    std::string m_Namespace;  // "scene" or ""
    std::string m_Name;       // "LightComponent"
    bool m_IsCreationLintExempt = false;  // .CreationLintExempt = "<why>": also a plain value of non-entity store code

    std::string Qualified() const
    {
        return m_Namespace.empty() ? m_Name : m_Namespace + "::" + m_Name;
    }
};

struct ComponentLintOptions
{
    std::vector<std::string> m_MarkedHeaders;  // --marked: headers with entity store markers (the types the rules apply to)
    std::vector<std::string> m_CreationCalls;  // --creation-call: more function names that take a new component value
    std::vector<std::string> m_Files;          // the files to check
    std::string m_Stamp;                       // touched when nothing was found (CMake OUTPUT)
};

// The marked types of one parsed header.
std::vector<MarkedType> CollectMarkedTypes(const FileModel& model);

// The findings in one file's text (line, column, message ending in [rule]).
std::vector<Diagnostic> LintComponentCreation(std::string_view text, const std::vector<MarkedType>& marked,
                                              const std::vector<std::string>& creationCalls);

// The whole pass: prints `file:line:column: error: ...` per finding; 0 clean, 1 findings, 2 unreadable input.
int RunComponentLint(const ComponentLintOptions& options);

struct RunStats
{
    uint32_t m_FileCount = 0;
    uint32_t m_CacheHits = 0;
    uint32_t m_ParsedCount = 0;
    uint32_t m_WrittenCount = 0;
    uint32_t m_Errors = 0;
    std::vector<std::string> m_AccessDiagnostics;  // the formatted lines of the checks across systems (AccessCheck.h), errors and warnings
    double m_Seconds = 0.0;
};

// Returns 0 on success, 1 when --check found a stale output, 2 on errors (printed to stderr).
int Run(const RunOptions& options, RunStats& stats);

// --list-outputs: prints "<input>\t<output file>" for every file a run with these options would write per input (the .meta.cpp or
// .systems.inl, plus the category and access files), without reading or writing anything. Returns 0, or 2 on a naming error.
int ListOutputs(const RunOptions& options, std::FILE* to);
} // namespace metagen
