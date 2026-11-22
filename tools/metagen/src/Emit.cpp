// tools/metagen/src/Emit.cpp
// Writes the generated C++ for one parsed file, in either runtime variant, and the per-target registry file.
// Generated code never spells a field's C++ type: sizes, counts and vector ops come from decltype/sizeof on the
// member, so a type name written relative to a namespace inside the header still compiles here at global scope.
// The table variant keeps the spelled type name as data for the registry to resolve; the template variant derives
// type ids from the member pointer.
// Every `writer << ...;` statement below writes at most one generated line and ends it with "\n", so the shape of the
// output can be read straight from the source.
#include <cstdio>
#include <set>

#include "Metagen.h"

namespace metagen
{
namespace
{
std::string Quote(std::string_view text)
{
    std::string out = "\"";
    for (char character : text)
    {
        switch (character)
        {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (static_cast<unsigned char>(character) < 0x20)
                {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\x%02x", static_cast<unsigned char>(character));
                    out += buffer;
                }
                else
                {
                    out.push_back(character);
                }
        }
    }
    out.push_back('"');
    return out;
}

// Attribute values written as a single string literal lose their quotes: `tooltip = "Scale"` stores `Scale`.
std::string AttributeValue(const std::string& value)
{
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"' && value.find('"', 1) == value.size() - 1)
    {
        return value.substr(1, value.size() - 2);
    }
    return value;
}

std::string Hex64(uint64_t value)
{
    char buffer[24];
    std::snprintf(buffer, sizeof(buffer), "0x%016llxull", static_cast<unsigned long long>(value));
    return buffer;
}

std::string Hex32(uint32_t value)
{
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "0x%08xu", static_cast<unsigned>(value));
    return buffer;
}

uint32_t FieldFlagsOf(const FieldDeclaration& field)
{
    uint32_t flags = 0;
    for (const Attribute& attribute : field.m_Attributes)
    {
        if (attribute.m_Key == "transient")
        {
            flags |= 1u; // reflect::field_flags::TRANSIENT
        }
    }
    return flags;
}

const char* ContainerName(ContainerType container)
{
    switch (container)
    {
        case ContainerType::ARRAY:
            return "reflect::ContainerType::ARRAY";
        case ContainerType::VECTOR:
            return "reflect::ContainerType::VECTOR";
        default:
            return "reflect::ContainerType::NONE";
    }
}

struct Writer
{
    std::string m_Out;

    Writer& operator<<(std::string_view text)
    {
        m_Out.append(text);
        return *this;
    }
    Writer& operator<<(uint64_t value)
    {
        m_Out += std::to_string(value);
        return *this;
    }
};

// `{ "key", "value" }, ` for each attribute: the items of one initializer line.
std::string AttributeItems(const std::vector<Attribute>& attributeExpression)
{
    std::string items;
    for (const Attribute& attribute : attributeExpression)
    {
        items += "{ " + Quote(attribute.m_Key) + ", " + Quote(AttributeValue(attribute.m_Value)) + " }, ";
    }
    return items;
}

// `//[[meta::property[.Serialize = true]]]` comment tags: each becomes a compile-time check that the designators are
// fields of the real struct meta::Property (or Struct / Enum) and that the values have the right types. Assignments
// instead of a designated initializer, so the order the user wrote them in does not matter.
void EmitTagChecks(Writer& writer, const std::string& owner, const std::vector<TagCheck>& checks)
{
    for (const TagCheck& check : checks)
    {
        writer << "// tag check: " << owner << " -> meta::" << check.m_Type << "\n";
        writer << "static_assert\n";
        writer << "(\n";
        writer << "    []\n";
        writer << "    {\n";
        writer << "        meta::" << check.m_Type << " tag{};\n";
        for (const Attribute& designator : check.m_Designators)
        {
            writer << "        tag." << designator.m_Key << " = " << designator.m_Value << ";\n";
        }
        writer << "        static_cast<void>(tag);\n";
        writer << "        return true;\n";
        writer << "    }()\n";
        writer << ");\n";
    }
}

// An Hlsl struct: the C++ layout must be the constant buffer layout metagen computed for the generated HlslSource text.
void EmitHlslLayoutChecks(Writer& writer, const TypeDeclaration& type)
{
    if (type.m_HlslSize == 0)
    {
        return;
    }
    const std::string name = "::" + type.QualifiedName();
    for (const FieldDeclaration& field : type.m_Fields)
    {
        writer << "static_assert(offsetof(" << name << ", " << field.m_Name << ") == "
               << static_cast<uint64_t>(field.m_HlslOffset) << ", " << Quote(type.QualifiedName() + "::" + field.m_Name + ": the C++ offset differs from the HLSL constant buffer layout (add padding members)") << ");\n";
    }
    writer << "static_assert(sizeof(" << name << ") == " << static_cast<uint64_t>(type.m_HlslSize) << ", "
           << Quote(type.QualifiedName() + ": the C++ size differs from the HLSL constant buffer size (add padding members)") << ");\n";
}

// Table variant: `const reflect::Attribute NAME[] = { ... };`, returns "NAME, count" or "nullptr, 0".
std::string EmitAttributeArray(Writer& writer, const std::string& name, const std::vector<Attribute>& attributes)
{
    if (attributes.empty())
    {
        return "nullptr, 0";
    }
    writer << "const reflect::Attribute " << name << "[] = { " << AttributeItems(attributes) << "};\n";
    return name + ", " + std::to_string(attributes.size());
}

// Template variant: a struct type carrying the attribute array; returns its name or "reflect::tmpl::NoAttributes".
std::string EmitAttributeType(Writer& writer, const std::string& name, const std::vector<Attribute>& attributes)
{
    if (attributes.empty())
    {
        return "reflect::tmpl::NoAttributes";
    }
    writer << "struct " << name << "\n";
    writer << "{\n";
    writer << "    static constexpr reflect::Attribute ITEMS[] = { " << AttributeItems(attributes) << "};\n";
    writer << "    static constexpr u32 STRING_COUNT = " << static_cast<uint64_t>(attributes.size()) << ";\n";
    writer << "};\n";
    return name;
}

// One row of FIELDS_<id>:
// `{ "name", hash, "type", 0, offsetof(T, name), element size, count, container, flags, vector ops, attributes, nullptr },`
void EmitTableField(
    Writer& writer,
    const std::string& qualifiedTypeName,
    const FieldDeclaration& field,
    const std::string& attributes
)
{
    const std::string member = qualifiedTypeName + "::" + field.m_Name;
    const std::string offset = "offsetof(" + qualifiedTypeName + ", " + field.m_Name + ")";
    std::string elementSize = "sizeof(" + member + ")";
    std::string count = "1";
    std::string vectorOps = "nullptr";
    if (field.m_ContainerType == ContainerType::ARRAY)
    {
        elementSize = "sizeof(" + member + "[0])";
        count = "sizeof(" + member + ") / sizeof(" + member + "[0])";
    }
    else if (field.m_ContainerType == ContainerType::VECTOR)
    {
        elementSize = "sizeof(decltype(" + member + ")::value_type)";
        vectorOps = "reflect::VectorOperationsFor<decltype(" + member + ")>()";
    }
    writer << "    { " << Quote(field.m_Name) << ", " << Hex64(Fnv1a64(field.m_Name)) << ", " << Quote(field.m_Type)
           << ", 0, " << offset << ", " << elementSize << ", " << count << ", " << ContainerName(field.m_ContainerType)
           << ", " << static_cast<uint64_t>(FieldFlagsOf(field)) << ", " << vectorOps << ", " << attributes
           << ", nullptr },\n";
}

void EmitTableStruct(Writer& writer, const TypeDeclaration& type, const std::string& id, const std::string& source)
{
    const std::string qualified = "::" + type.QualifiedName();
    const std::string typeAttributes = EmitAttributeArray(writer, "ATTRIBUTES_" + id, type.m_Attributes);
    std::vector<std::string> fieldAttributes;
    for (const FieldDeclaration& field : type.m_Fields)
    {
        const std::string name = "ATTRIBUTES_" + id + "_" + field.m_Name;
        fieldAttributes.push_back(EmitAttributeArray(writer, name, field.m_Attributes));
    }
    if (!type.m_Fields.empty())
    {
        writer << "// name, name hash, element type, type id (0: by name), offset, element size, count, container, "
                  "flags,\n";
        writer << "// vector ops, attributes, attribute count, resolved type\n";
        writer << "reflect::FieldInfo FIELDS_" << id << "[] = {\n";
        for (size_t i = 0; i < type.m_Fields.size(); ++i)
        {
            EmitTableField(writer, qualified, type.m_Fields[i], fieldAttributes[i]);
        }
        writer << "};\n";
    }
    const std::string fields =
        type.m_Fields.empty() ? "nullptr, 0" : "FIELDS_" + id + ", " + std::to_string(type.m_Fields.size());
    writer << "reflect::TypeInfo TYPE_" << id << " = {\n";
    writer << "    " << Quote(type.QualifiedName()) << ", " << Quote(type.m_Namespace) << ", "
           << Hex64(Fnv1a64(type.QualifiedName())) << ", reflect::TypeCode::STRUCT,\n";
    writer << "    sizeof(" << qualified << "), alignof(" << qualified << "), " << fields << ", nullptr, 0, false, "
           << typeAttributes << ",\n";
    writer << "    nullptr, nullptr, " << Quote(source) << ",\n";
    writer << "};\n";
    writer << "\n";
}

// ---- entity store component rows (EmitOptions::m_EmitComponents; engine/entities/ComponentRow.h is the runtime side)

// The lifetime functions of one component: plain functions, so a debugger steps into readable code. Each is referenced
// by the row (even where the row stores nullptr for a tag or a trivially destructible type), so none is unused.
void EmitComponentFunctions(Writer& writer, const TypeDeclaration& type, const std::string& id)
{
    const std::string qualified = "::" + type.QualifiedName();
    writer << "void ComponentDefaultConstruct_" << id << "(void* column, u32 index)\n";
    writer << "{\n";
    writer << "    ::new (static_cast<" << qualified << "*>(column) + index) " << qualified << "();\n";
    writer << "}\n";
    writer << "\n";
    writer << "void ComponentMoveConstruct_" << id << "(void* src, void* column, u32 index)\n";
    writer << "{\n";
    writer << "    ::new (static_cast<" << qualified << "*>(column) + index) " << qualified << "(std::move(*static_cast<"
           << qualified << "*>(src)));\n";
    writer << "}\n";
    writer << "\n";
    writer << "void ComponentDestroy_" << id << "(void* column, u32 index)\n";
    writer << "{\n";
    writer << "    (static_cast<" << qualified << "*>(column) + index)->~" << type.m_Name << "();\n";
    writer << "}\n";
    writer << "\n";
    writer << "void ComponentMoveAssign_" << id << "(void* src, void* column, u32 index)\n";
    writer << "{\n";
    writer << "    static_cast<" << qualified << "*>(column)[index] = std::move(*static_cast<" << qualified << "*>(src));\n";
    writer << "}\n";
    writer << "\n";
    writer << "void ComponentDefaultConstructRange_" << id << "(void* column, u32 first, u32 count)\n";
    writer << "{\n";
    writer << "    for (u32 i = 0; i < count; ++i)\n";
    writer << "    {\n";
    writer << "        ::new (static_cast<" << qualified << "*>(column) + first + i) " << qualified << "();\n";
    writer << "    }\n";
    writer << "}\n";
    writer << "\n";
    writer << "void ComponentMoveConstructRange_" << id << "(void* src, void* column, u32 first, u32 count)\n";
    writer << "{\n";
    writer << "    for (u32 i = 0; i < count; ++i)\n";
    writer << "    {\n";
    writer << "        ::new (static_cast<" << qualified << "*>(column) + first + i) " << qualified
           << "(std::move(static_cast<" << qualified << "*>(src)[i]));\n";
    writer << "    }\n";
    writer << "}\n";
    writer << "\n";
}

// The layout hash of one component (core::LayoutHashBegin / LayoutHashField, engine/core/Hash.h): metagen writes the names
// and spelled types, the compiler supplies size, alignment and offsets. A constexpr constant, so it costs no run time.
void EmitComponentLayoutHash(Writer& writer, const TypeDeclaration& type, const std::string& id)
{
    const std::string qualified = "::" + type.QualifiedName();
    writer << "constexpr u64 LAYOUT_HASH_" << id << " = []\n";
    writer << "{\n";
    writer << "    u64 hash = core::LayoutHashBegin(sizeof(" << qualified << "), alignof(" << qualified << "));\n";
    for (const FieldDeclaration& field : type.m_Fields)
    {
        writer << "    hash = core::LayoutHashField(hash, " << Quote(field.m_Name) << ", " << Quote(field.m_Type) << ", offsetof("
               << qualified << ", " << field.m_Name << "));\n";
    }
    writer << "    return hash;\n";
    writer << "}();\n";
}

// One initializer of COMPONENT_ROWS_<stem>[]. `typeInfo` is the address of the reflected TypeInfo, or "nullptr".
void EmitComponentRow(Writer& writer, const TypeDeclaration& type, const std::string& id, const std::string& typeInfo)
{
    const std::string qualified = "::" + type.QualifiedName();
    const std::string isTag = "std::is_empty_v<" + qualified + ">";
    writer << "    {\n";
    writer << "        .m_Name = " << Quote(type.QualifiedName()) << ",\n";
    writer << "        .m_Id = " << Hex32(Fnv1a32(type.QualifiedName())) << ",\n";
    writer << "        .m_Size = " << isTag << " ? 1u : static_cast<u32>(sizeof(" << qualified << ")),\n";
    writer << "        .m_Align = " << isTag << " ? 1u : static_cast<u32>(alignof(" << qualified << ")),\n";
    writer << "        .m_Flags = " << isTag << " ? entities::COMPONENT_FLAG_TAG\n";
    writer << "                 : std::is_trivially_copyable_v<" << qualified << "> && std::is_trivially_destructible_v<"
           << qualified << "> ? entities::COMPONENT_FLAG_TRIVIALLY_COPYABLE\n";
    writer << "                 : 0u,\n";
    writer << "        .m_DefaultConstruct = " << isTag << " ? nullptr : &ComponentDefaultConstruct_" << id << ",\n";
    writer << "        .m_MoveConstruct = " << isTag << " ? nullptr : &ComponentMoveConstruct_" << id << ",\n";
    writer << "        .m_Destroy = " << isTag << " || std::is_trivially_destructible_v<" << qualified
           << "> ? nullptr : &ComponentDestroy_" << id << ",\n";
    writer << "        .m_MoveAssign = " << isTag << " ? nullptr : &ComponentMoveAssign_" << id << ",\n";
    writer << "        .m_DefaultConstructRange = " << isTag << " ? nullptr : &ComponentDefaultConstructRange_" << id << ",\n";
    writer << "        .m_MoveConstructRange = " << isTag << " ? nullptr : &ComponentMoveConstructRange_" << id << ",\n";
    writer << "        .m_Type = " << typeInfo << ",\n";
    writer << "        .m_LayoutHash = LAYOUT_HASH_" << id << ",\n";
    writer << "    },\n";
}

void EmitTableEnum(Writer& writer, const TypeDeclaration& type, const std::string& id, const std::string& source)
{
    const std::string qualified = "::" + type.QualifiedName();
    const std::string typeAttributes = EmitAttributeArray(writer, "ATTRIBUTES_" + id, type.m_Attributes);
    if (!type.m_Enumerators.empty())
    {
        writer << "const reflect::EnumValue VALUES_" << id << "[] = {\n";
        for (const EnumeratorDeclaration& value : type.m_Enumerators)
        {
            writer << "    { " << Quote(value.m_Name) << ", static_cast<i64>(" << qualified << "::" << value.m_Name
                   << ") },\n";
        }
        writer << "};\n";
    }
    const std::string values =
        type.m_Enumerators.empty() ? "nullptr, 0" : "VALUES_" + id + ", " + std::to_string(type.m_Enumerators.size());
    const std::string isSigned = "std::is_signed_v<std::underlying_type_t<" + qualified + ">>";
    writer << "reflect::TypeInfo TYPE_" << id << " = {\n";
    writer << "    " << Quote(type.QualifiedName()) << ", " << Quote(type.m_Namespace) << ", "
           << Hex64(Fnv1a64(type.QualifiedName())) << ", reflect::TypeCode::ENUM,\n";
    writer << "    sizeof(" << qualified << "), alignof(" << qualified << "), nullptr, 0, " << values << ", "
           << isSigned << ", " << typeAttributes << ",\n";
    writer << "    nullptr, nullptr, " << Quote(source) << ",\n";
    writer << "};\n";
    writer << "\n";
}

void EmitTemplateStruct(Writer& writer, const TypeDeclaration& type, const std::string& id)
{
    const std::string qualified = "::" + type.QualifiedName();
    const std::string typeAttributes = EmitAttributeType(writer, "Attributes_" + id, type.m_Attributes);
    std::vector<std::string> fieldAttributes;
    for (const FieldDeclaration& field : type.m_Fields)
    {
        const std::string name = "Attributes_" + id + "_" + field.m_Name;
        fieldAttributes.push_back(EmitAttributeType(writer, name, field.m_Attributes));
    }
    // The closing ">;" ends the last line: the head line when there are no fields, else the last field's line.
    const char* headEnd = type.m_Fields.empty() ? ">;\n" : ",\n";
    writer << "using Descriptor_" << id << " = reflect::tmpl::Struct<" << qualified << ", "
           << Quote(type.QualifiedName()) << ", " << Quote(type.m_Namespace) << ", " << typeAttributes << headEnd;
    for (size_t i = 0; i < type.m_Fields.size(); ++i)
    {
        const FieldDeclaration& field = type.m_Fields[i];
        const char* lineEnd = i + 1 == type.m_Fields.size() ? ">>;\n" : ">,\n";
        writer << "    reflect::tmpl::Field<&" << qualified << "::" << field.m_Name << ", " << Quote(field.m_Name)
               << ", offsetof(" << qualified << ", " << field.m_Name << "), "
               << static_cast<uint64_t>(FieldFlagsOf(field)) << ", " << fieldAttributes[i] << lineEnd;
    }
    writer << "\n";
}

void EmitTemplateEnum(Writer& writer, const TypeDeclaration& type, const std::string& id)
{
    const std::string qualified = "::" + type.QualifiedName();
    const std::string typeAttributes = EmitAttributeType(writer, "Attributes_" + id, type.m_Attributes);
    const char* headEnd = type.m_Enumerators.empty() ? ">;\n" : ",\n";
    writer << "using Descriptor_" << id << " = reflect::tmpl::Enum<" << qualified << ", " << Quote(type.QualifiedName())
           << ", " << Quote(type.m_Namespace) << ", " << typeAttributes << headEnd;
    for (size_t i = 0; i < type.m_Enumerators.size(); ++i)
    {
        const EnumeratorDeclaration& value = type.m_Enumerators[i];
        const char* lineEnd = i + 1 == type.m_Enumerators.size() ? ">>;\n" : ">,\n";
        writer << "    reflect::tmpl::Enumerator<" << qualified << "::" << value.m_Name << ", " << Quote(value.m_Name)
               << lineEnd;
    }
    writer << "\n";
}

// Emits the arrays of a value list bottom-up; returns "NAME, count" or "nullptr, 0". Child arrays are named
// <prefix>VALUES_<counter>; the prefix carries the file stem, so the files of one target can share a batch
// translation unit (metagen_target BATCH_SIZE).
std::string EmitValues(
    Writer& writer,
    const std::vector<TableValue>& values,
    const std::string& name,
    const std::string& prefix,
    int& counter
)
{
    if (values.empty())
    {
        return "nullptr, 0";
    }
    std::vector<std::string> children;
    for (const TableValue& value : values)
    {
        const std::string child = prefix + "VALUES_" + std::to_string(counter++);
        children.push_back(EmitValues(writer, value.m_Items, child, prefix, counter));
    }
    writer << "const reflect::MetaValue " << name << "[] = {\n";
    for (size_t i = 0; i < values.size(); ++i)
    {
        const TableValue& value = values[i];
        const char* kind = value.m_Type == MetaValueType::STRING   ? "STRING"
                           : value.m_Type == MetaValueType::LIST   ? "LIST"
                           : value.m_Type == MetaValueType::OBJECT ? "OBJECT"
                                                               : "WORD";
        // STRING text keeps its escapes as written in the .meta file: emit it between quotes unchanged.
        const std::string text = value.m_Type == MetaValueType::STRING ? "\"" + value.m_Text + "\"" : Quote(value.m_Text);
        std::string defaultText = value.m_Default;
        if (!(defaultText.size() >= 2 && defaultText.front() == '"'))
        {
            defaultText = Quote(defaultText);
        }
        writer << "    { reflect::MetaValueType::" << kind << ", " << Quote(value.m_Key) << ", " << text << ", "
               << defaultText << ", " << children[i] << " },\n";
    }
    writer << "};\n";
    return name + ", " + std::to_string(values.size());
}
// ---- entity store systems (EmitSystemsFile; engine/entities/SystemRaw.h is the runtime side)

// The groups of a generated row (<Name>Row, EmitAccessFile), in declaration order: the row's designated initializer
// (EmitAccessStructSystem) must follow it. A group exists only when the system lists something for it, so `row.Add` of a
// system without .Add is a plain missing-member compile error.
constexpr const char* ROW_GROUPS[] = {
    "Read", "Write", "OptRead", "OptWrite", "OptHas", "Add", "Remove", "Destroy", "ReadSingleton", "WriteSingleton",
};

// The value of designator `key`, or "" when the tag does not set it.
std::string DesignatorValue(const SystemDeclaration& system, std::string_view key)
{
    for (const Attribute& designator : system.m_Designators)
    {
        if (designator.m_Key == key)
        {
            return designator.m_Value;
        }
    }
    return {};
}

// The constructor arguments that make parameter `index` for the current chunk / row (see SystemRaw.h for the helpers).
std::string SystemArgument(const SystemDeclaration& system, size_t index)
{
    const SystemParam& param = system.m_Params[index];
    const std::string alias = "MetaParam_" + system.m_Name + "_" + std::to_string(index);
    const std::string number = std::to_string(index);
    switch (param.m_Type)
    {
        case SystemParamType::ENTITY:
            return alias + "(context.m_Core, chunk.m_Archetype, columns, row)";
        case SystemParamType::QUERY:
            return alias + "(context.m_Core, entities::GetQueryRaw(context, " + number + "))";
        case SystemParamType::ARCHETYPE_VIEW:
        case SystemParamType::CHUNK_COLUMNS:
            return alias + "(context.m_Core, chunk.m_Archetype, chunk.m_Begin, chunk.m_End)";
        case SystemParamType::WORLD_VIEW:
            return alias + "(context.m_Core, context.m_FrameIndex)";
        case SystemParamType::COMMANDS:
            return "entities::Commands(context.m_Commands)";
        case SystemParamType::SINGLETON:
            return "singleton" + number;
        case SystemParamType::ACCESS_STRUCT:
            return "access";
    }
    return {};
}

// The entities::AccessMode and entities::Presence of one row-struct list (.Write, .Read, .Has, .Without, .OptRead, .OptWrite, .OptHas).
// OptWrite is a WRITE (the scheduler counts it as one) and never adds the component. Add and Remove are not query entries.
const char* AccessListMode(const SystemAccessEntry& entry)
{
    if (entry.m_List == "Write" || entry.m_List == "OptWrite")
    {
        return "WRITE";
    }
    if (entry.m_List == "Read" || entry.m_List == "OptRead")
    {
        return "READ";
    }
    return entry.m_List == "OptHas" ? "EXISTS" : "NONE";
}

const char* AccessListPresence(const SystemAccessEntry& entry)
{
    if (entry.m_List == "Without")
    {
        return "EXCLUDED";
    }
    return entry.m_List.rfind("Opt", 0) == 0 ? "OPTIONAL" : "REQUIRED";
}

// The component lists: the entries of the RawComponentAccess table (the query and the access bits). Add and Remove are
// staged commands and take no part in the query.
bool IsComponentList(const SystemAccessEntry& entry)
{
    return entry.m_List == "Write" || entry.m_List == "Read" || entry.m_List == "Has" || entry.m_List == "Without" ||
           entry.m_List == "OptRead" || entry.m_List == "OptWrite" || entry.m_List == "OptHas";
}

bool IsSingletonList(const SystemAccessEntry& entry)
{
    return entry.m_List == "ReadSingleton" || entry.m_List == "WriteSingleton";
}

// True when the system stages structural changes (Add, Remove or Destroy): it then gets a COMMANDS parameter, the same
// thing a hand-written `entities::Commands` parameter does, so the schedule gives it one command buffer per chunk and a flush.
bool HasStructuralList(const SystemDeclaration& system)
{
    for (const SystemAccessEntry& entry : system.m_AccessEntries)
    {
        if (entry.m_List == "Add" || entry.m_List == "Remove" || entry.m_List == "Destroy")
        {
            return true;
        }
    }
    return false;
}

// The initializer of one group of the row, for example `.Read = { .Velocity = static_cast<const V*>(columns[1])[rowIndex] }`;
// "" when the system lists nothing for the group. The staged groups hold the command buffer and the entity.
std::string RowGroupInitializer(const SystemDeclaration& system, const std::string& group)
{
    std::string members;
    bool isDeclared = false;
    size_t column = 0;
    for (const SystemAccessEntry& entry : system.m_AccessEntries)
    {
        const size_t thisColumn = column;
        column += IsComponentList(entry) ? 1 : 0;
        if (entry.m_List != group)
        {
            continue;
        }
        isDeclared = true;
        const std::string columnText = "columns[" + std::to_string(thisColumn) + "]";
        const std::string type = (group == "Read" || group == "OptRead" ? "const " : "") + entry.m_Type;
        std::string value;
        if (group == "Read" || group == "Write")
        {
            value = "static_cast<" + type + "*>(" + columnText + ")[rowIndex]";
        }
        else if (group == "OptRead" || group == "OptWrite")
        {
            value = columnText + " != nullptr ? static_cast<" + type + "*>(" + columnText + ") + rowIndex : nullptr";
        }
        else if (group == "OptHas")
        {
            value = "has" + entry.m_Member;
        }
        else if (IsSingletonList(entry))
        {
            value = "singleton" + entry.m_Member;
        }
        if (!value.empty())
        {
            members += (members.empty() ? "" : ", ") + std::string(".") + entry.m_Member + " = " + value;
        }
    }
    if (!isDeclared)
    {
        return {};
    }
    if (group == "Add" || group == "Remove" || group == "Destroy")
    {
        members = ".m_Buffer = context.m_Commands, .m_Entity = entity";
    }
    return "." + group + " = { " + members + " },";
}

// A row system (.AccessStruct = true): the component rows as one constant array, a chunk function that makes one
// <Name>Row (declared in <stem>.access.inl) per row of the chunk and calls the system, and the RawParam table: one
// ARCHETYPE parameter for the components, one COMMANDS parameter when the system stages structural changes, one SINGLETON
// parameter per singleton. No template of ours is instantiated except CommandBuffer::AddInPlace<T> for an .Add entry.
void EmitAccessStructSystem(Writer& writer, const SystemDeclaration& system)
{
    const std::string& name = system.m_Name;
    const bool hasCommands = HasStructuralList(system);
    writer << "// ---- " << name << " (row struct " << name << "Row)\n";
    writer << "constexpr entities::RawComponentAccess ACCESS_" << name << "[] = {\n";
    for (const SystemAccessEntry& entry : system.m_AccessEntries)
    {
        if (!IsComponentList(entry))
        {
            continue;
        }
        writer << "    { .m_Id = entities::TypeId<" << entry.m_Type << ">(), .m_Name = entities::TypeName<" << entry.m_Type
               << ">(), .m_Mode = entities::AccessMode::" << AccessListMode(entry) << ", .m_Presence = entities::Presence::"
               << AccessListPresence(entry) << ", .m_IsTag = std::is_empty_v<" << entry.m_Type << "> },\n";
    }
    writer << "};\n";
    writer << "void MetaRunChunk_" << name << "(entities::SystemRunState& context)\n";
    writer << "{\n";
    writer << "    const entities::RawChunk chunk = entities::GetChunkRaw(context);\n";
    writer << "    void* columns[std::size(ACCESS_" << name << ")];\n";
    writer << "    entities::ResolveColumnsRaw(*chunk.m_Archetype, ACCESS_" << name << ", columns);\n";
    // Once per chunk: whether this archetype has each OptHas component (a tag has no column to look at), and the singletons.
    size_t singleton = hasCommands ? 2 : 1;  // parameter 0 is the ARCHETYPE parameter of the components, 1 the COMMANDS one
    for (const SystemAccessEntry& entry : system.m_AccessEntries)
    {
        if (entry.m_List == "OptHas")
        {
            writer << "    const bool has" << entry.m_Member
                   << " = entities::ArchetypeHas(*chunk.m_Archetype, entities::ComponentIndexOf(entities::TypeId<" << entry.m_Type
                   << ">(), entities::TypeName<" << entry.m_Type << ">()));\n";
        }
        else if (IsSingletonList(entry))
        {
            const std::string type = (entry.m_List == "ReadSingleton" ? "const " : "") + entry.m_Type;
            writer << "    " << type << "& singleton" << entry.m_Member << " = *static_cast<" << type
                   << "*>(entities::GetSingletonRaw(context, " << singleton++ << "));\n";
        }
    }
    writer << "    for (u32 rowIndex = chunk.m_Begin; rowIndex < chunk.m_End; ++rowIndex)\n";
    writer << "    {\n";
    writer << "        entities::BreakOnEntityRaw(context, *chunk.m_Archetype, rowIndex);\n";
    writer << "        const entities::EntityHandle entity = entities::ArchetypeEntities(*chunk.m_Archetype)[rowIndex];\n";
    writer << "        const " << name << "Row row{\n";
    // One initializer per declared group, in the order the struct declares them (designated initializers must follow it).
    for (const char* group : ROW_GROUPS)
    {
        const std::string initializer = RowGroupInitializer(system, group);
        if (!initializer.empty())
        {
            writer << "            " << initializer << "\n";
        }
    }
    writer << "            .m_Entity = entity,\n";
    writer << "        };\n";
    writer << "        " << name << "(row);\n";
    writer << "    }\n";
    writer << "}\n";
    writer << "const entities::RawParam PARAMS_" << name << "[] = {\n";
    writer << "    { entities::ParamType::ARCHETYPE, ACCESS_" << name << ", {} },\n";
    if (hasCommands)
    {
        writer << "    { entities::ParamType::COMMANDS },\n";
    }
    for (const SystemAccessEntry& entry : system.m_AccessEntries)
    {
        if (IsSingletonList(entry))
        {
            writer << "    { entities::ParamType::SINGLETON, {}, entities::SINGLETON_PARAM_ROW<" << entry.m_Type << ", "
                   << (entry.m_List == "WriteSingleton" ? "true" : "false") << "> },\n";
        }
    }
    writer << "};\n";
}

// One system: the parameter aliases, the chunk function and the RawParam table. Kept as small as the runtime allows:
// every helper is an out-of-line function of SystemRaw.cpp, the access rows are the compiler's (ComponentRows()), and the
// only per-system code is the row loop and the direct call, which the compiler may inline.
void EmitSystem(Writer& writer, const SystemDeclaration& system)
{
    if (system.IsAccessStruct())
    {
        EmitAccessStructSystem(writer, system);
        return;
    }
    const std::string& name = system.m_Name;
    writer << "// ---- " << name << "\n";
    for (size_t i = 0; i < system.m_Params.size(); ++i)
    {
        const SystemParam& param = system.m_Params[i];
        if (param.m_Type != SystemParamType::COMMANDS)
        {
            writer << "using MetaParam_" << name << "_" << i << " = " << param.m_TypeText << ";\n";
        }
    }
    writer << "void MetaRunChunk_" << name << "(entities::SystemRunState& context)\n";
    writer << "{\n";
    int iterated = -1;
    for (size_t i = 0; i < system.m_Params.size(); ++i)
    {
        const SystemParamType type = system.m_Params[i].m_Type;
        if (type == SystemParamType::ENTITY || type == SystemParamType::ARCHETYPE_VIEW || type == SystemParamType::CHUNK_COLUMNS)
        {
            iterated = static_cast<int>(i);
        }
    }
    if (iterated >= 0)
    {
        writer << "    const entities::RawChunk chunk = entities::GetChunkRaw(context);\n";
    }
    const bool isPerEntity = iterated >= 0 && system.m_Params[static_cast<size_t>(iterated)].m_Type == SystemParamType::ENTITY;
    if (isPerEntity)
    {
        const std::string definition = "MetaParam_" + name + "_" + std::to_string(iterated) + "::Definition";
        writer << "    entities::detail::Columns<" << definition << "> columns;\n";
        writer << "    entities::ResolveColumnsRaw(*chunk.m_Archetype, " << definition << "::ComponentRows(), columns.data());\n";
    }
    for (size_t i = 0; i < system.m_Params.size(); ++i)
    {
        const SystemParam& param = system.m_Params[i];
        if (param.m_Type == SystemParamType::SINGLETON)
        {
            const std::string type = (param.m_IsWrite ? "" : "const ") + std::string("MetaParam_") + name + "_" + std::to_string(i);
            writer << "    " << type << "& singleton" << i << " = *static_cast<" << type << "*>(entities::GetSingletonRaw(context, " << i
                   << "));\n";
        }
    }
    std::string call = name + "(";
    for (size_t i = 0; i < system.m_Params.size(); ++i)
    {
        call += (i == 0 ? "" : ", ") + SystemArgument(system, i);
    }
    call += ");\n";
    if (isPerEntity)
    {
        writer << "    for (u32 row = chunk.m_Begin; row < chunk.m_End; ++row)\n";
        writer << "    {\n";
        writer << "        entities::BreakOnEntityRaw(context, *chunk.m_Archetype, row);\n";
        writer << "        " << call;
        writer << "    }\n";
    }
    else
    {
        writer << "    " << call;
    }
    writer << "}\n";
    if (system.m_Params.empty())
    {
        return;  // no table: AddSystemRaw takes an empty span
    }
    writer << "const entities::RawParam PARAMS_" << name << "[] = {\n";
    for (size_t i = 0; i < system.m_Params.size(); ++i)
    {
        const SystemParam& param = system.m_Params[i];
        const std::string alias = "MetaParam_" + name + "_" + std::to_string(i);
        switch (param.m_Type)
        {
            case SystemParamType::ENTITY:
            case SystemParamType::QUERY:
            case SystemParamType::ARCHETYPE_VIEW:
            case SystemParamType::CHUNK_COLUMNS:
            case SystemParamType::WORLD_VIEW:
            {
                const char* type = param.m_Type == SystemParamType::ENTITY  ? "ENTITY"
                                   : param.m_Type == SystemParamType::QUERY ? "QUERY"
                                   : param.m_Type == SystemParamType::WORLD_VIEW ? "WORLD"
                                                                                 : "ARCHETYPE";
                writer << "    { entities::ParamType::" << type << ", " << alias << "::Definition::ComponentRows(), " << alias
                       << "::Definition::SingletonRows() },\n";
                break;
            }
            case SystemParamType::COMMANDS:
                writer << "    { entities::ParamType::COMMANDS },\n";
                break;
            case SystemParamType::SINGLETON:
                writer << "    { entities::ParamType::SINGLETON, {}, entities::SINGLETON_PARAM_ROW<" << alias << ", "
                       << (param.m_IsWrite ? "true" : "false") << "> },\n";
                break;
            case SystemParamType::ACCESS_STRUCT:
                break;  // EmitAccessStructSystem writes the table of these systems
        }
    }
    writer << "};\n";
}

// The constant row of one system (entities::RawSystemRow) and its one-line registration function. A row of plain values,
// not a SystemDesc: building SystemDesc's strings inline cost most of the compile time of a generated system (measured,
// engine/entities/BENCHMARKS.md "Compile time per system"); AddSystemRow builds them once, out of line. The designated
// initializers follow RawSystemRow's member order.
void EmitSystemRegistration(Writer& writer, const SystemDeclaration& system)
{
    std::string systemName = DesignatorValue(system, "Name");
    if (systemName.empty())
    {
        systemName = Quote(system.QualifiedName());
    }
    std::string parallel = DesignatorValue(system, "Parallel");
    if (parallel == "AUTO" || parallel == "ALWAYS" || parallel == "NEVER")
    {
        parallel = "entities::ParallelMode::" + parallel;
    }
    struct Member
    {
        const char* m_Field;
        std::string m_Value;
    };
    const std::string after = DesignatorValue(system, "After");
    const std::string before = DesignatorValue(system, "Before");
    const Member members[] = {
        { "m_Name", systemName },
        { "m_Stage", DesignatorValue(system, "Stage") },
        { "m_After", after },
        { "m_Before", before },
        { "m_ForceSerial", DesignatorValue(system, "ForceSerial") },
        { "m_ChunkRows", DesignatorValue(system, "ChunkRows") },
        { "m_Parallel", parallel },
        { "m_Exclusive", DesignatorValue(system, "Exclusive") },
    };
    writer << "const entities::RawSystemRow SYSTEM_" << system.m_Name << " = {\n";
    for (const Member& member : members)
    {
        if (!member.m_Value.empty())
        {
            writer << "    ." << member.m_Field << " = " << member.m_Value << ",\n";
        }
    }
    if (!system.m_Params.empty())
    {
        writer << "    .m_Params = PARAMS_" << system.m_Name << ",\n";
    }
    writer << "    .m_RunChunk = &MetaRunChunk_" << system.m_Name << ",\n";
    writer << "};\n";
    writer << "void MetaRegisterSystem_" << system.m_Name << "(entities::Schedule& schedule)\n";
    writer << "{\n";
    writer << "    entities::AddSystemRow(schedule, SYSTEM_" << system.m_Name << ");\n";
    writer << "}\n";
}

bool IsUnusedSystem(const SystemDeclaration& system)
{
    return DesignatorValue(system, "Unused") == "true";
}
}  // namespace

std::string MakeIdentifier(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (char character : text)
    {
        const bool ok = (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
                        (character >= '0' && character <= '9') || character == '_';
        out.push_back(ok ? character : '_');
    }
    if (out.empty() || (out[0] >= '0' && out[0] <= '9'))
    {
        out.insert(out.begin(), '_');
    }
    return out;
}

std::string EmitFile(const FileModel& model, const EmitOptions& options)
{
    Writer writer;
    const bool table = options.m_Variant == RuntimeVariant::TABLE;
    // Records with a @schema become typed rows (TypedRecords.cpp); the others stay generic string trees.
    const TypedRecordEmit typed = EmitTypedRecords(model, options.m_Stem, options.m_SourcePath);
    std::vector<const RecordDeclaration*> untypedRecords;
    for (const RecordDeclaration& record : model.m_Records)
    {
        if (!IsTypedRecord(model, record))
        {
            untypedRecords.push_back(&record);
        }
    }
    bool anyVector = false;
    bool anyTagCheck = false;
    // Components of this file that get a row (only in a COMPONENTS run), in declaration order: the order of the rows.
    std::vector<const TypeDeclaration*> components;
    for (const TypeDeclaration& type : model.m_Types)
    {
        if (options.m_EmitComponents && IsComponent(type))
        {
            components.push_back(&type);
        }
        anyTagCheck |= !type.m_TagChecks.empty();
        for (const FieldDeclaration& field : type.m_Fields)
        {
            anyVector |= field.m_ContainerType == ContainerType::VECTOR;
            anyTagCheck |= !field.m_TagChecks.empty();
        }
    }
    writer << "// " << options.m_Stem << ".meta.cpp - generated by " << TOOL_VERSION
           << " (variant: " << (table ? "table" : "template") << ") from " << options.m_SourcePath
           << ". Do not edit.\n";
    if (!model.m_Types.empty())
    {
        writer << "#include " << Quote(options.m_IncludePath) << "\n";
        writer << "\n";
    }
    if (options.m_EmitComponents)
    {
        writer << "#include <entities/ComponentRow.h>\n";
    }
    if (!components.empty())
    {
        writer << "#include <core/Hash.h>\n";
        writer << "#include <entities/TypeRegistry.h>\n";
    }
    writer << "#include <reflect/Registry.h>\n";
    writer << typed.m_Includes;
    if (!model.m_Types.empty())
    {
        if (table && anyVector)
        {
            writer << "#include <reflect/VectorOperations.h>\n";
        }
        if (!table)
        {
            writer << "#include <reflect/TemplateReflection.h>\n";
        }
        if (anyTagCheck)
        {
            writer << "#include <reflect/MetaTags.h>\n";
        }
        writer << "\n";
        writer << "#include <cstddef>\n";
        if (!components.empty())
        {
            writer << "#include <new>\n";
        }
        writer << "#include <type_traits>\n";
        if (!components.empty())
        {
            writer << "#include <utility>\n";
        }
        writer << "\n";
        // offsetof on a type that is not standard-layout (a std::string member can make it so) is "conditionally
        // supported". Every compiler we build with supports it for types without virtual base classes, and tagged
        // structs have no base classes at all (the parser rejects them), so the layout is fixed. Only the generated
        // tables silence the warning, between push and pop; user code keeps it. clang targeting MSVC does not define
        // __GNUC__, hence the separate clang branch.
        writer << "#if defined(__clang__)\n";
        writer << "#pragma clang diagnostic push\n";
        writer << "#pragma clang diagnostic ignored \"-Winvalid-offsetof\"\n";
        writer << "#elif defined(__GNUC__)\n";
        writer << "#pragma GCC diagnostic push\n";
        writer << "#pragma GCC diagnostic ignored \"-Winvalid-offsetof\"\n";
        writer << "#endif\n";
    }
    writer << "\n";

    std::vector<std::string> ids;
    if (!model.m_Types.empty() || !model.m_Records.empty())
    {
        writer << "namespace\n";
        writer << "{\n";
        for (const TypeDeclaration& type : model.m_Types)
        {
            const std::string id = MakeIdentifier(type.QualifiedName());
            // No line numbers here: an edit above the type must not rewrite this file (no recompile, no relink).
            writer << "// ---- " << type.QualifiedName() << "\n";
            EmitTagChecks(writer, type.QualifiedName(), type.m_TagChecks);
            EmitHlslLayoutChecks(writer, type);
            for (const FieldDeclaration& field : type.m_Fields)
            {
                EmitTagChecks(writer, type.QualifiedName() + "::" + field.m_Name, field.m_TagChecks);
            }
            if (IsMarkerOnly(type))
            {
                // An entity store marker and nothing else: a row below (components in a COMPONENTS run) and the category constant
                // in <stem>.category.inl, no reflection table (its fields need not be reflected).
                continue;
            }
            ids.push_back(id);
            if (type.m_RecordType == DeclarationType::STRUCT)
            {
                table ? EmitTableStruct(writer, type, id, options.m_SourcePath) : EmitTemplateStruct(writer, type, id);
            }
            else
            {
                table ? EmitTableEnum(writer, type, id, options.m_SourcePath) : EmitTemplateEnum(writer, type, id);
            }
        }
        writer << typed.m_Tables;
        if (!untypedRecords.empty())
        {
            // Names carry the file stem (RECORDS_nodes, nodes_ENTRIES_0), unique within a target.
            const std::string prefix = options.m_Stem + "_";
            int counter = 0;
            std::vector<std::string> entries;
            for (const RecordDeclaration* record : untypedRecords)
            {
                const std::string name = prefix + "ENTRIES_" + std::to_string(counter++);
                entries.push_back(EmitValues(writer, record->m_Entries, name, prefix, counter));
            }
            writer << "const reflect::Record RECORDS_" << options.m_Stem << "[] = {\n";
            for (size_t i = 0; i < untypedRecords.size(); ++i)
            {
                const RecordDeclaration& record = *untypedRecords[i];
                writer << "    { " << Quote(record.m_Type) << ", " << Quote(record.m_Name) << ", " << entries[i] << ", "
                       << Quote(options.m_SourcePath) << ", " << static_cast<uint64_t>(record.m_Line) << " },\n";
            }
            writer << "};\n";
        }
        if (!components.empty())
        {
            writer << "// ---- entity store component rows (engine/entities/ComponentRow.h)\n";
            for (const TypeDeclaration* type : components)
            {
                EmitComponentFunctions(writer, *type, MakeIdentifier(type->QualifiedName()));
            }
            // The id is the FNV-1a of the parsed name; the template path hashes the compiler's spelling of the same
            // name (entities::TypeId). Both must agree, or one type would get two columns.
            for (const TypeDeclaration* type : components)
            {
                EmitComponentLayoutHash(writer, *type, MakeIdentifier(type->QualifiedName()));
            }
            for (const TypeDeclaration* type : components)
            {
                writer << "static_assert(entities::ComponentId<::" << type->QualifiedName() << ">() == "
                       << Hex32(Fnv1a32(type->QualifiedName())) << ", " << Quote("component id of " + type->QualifiedName())
                       << ");\n";
            }
            writer << "const entities::ComponentRow COMPONENT_ROWS_" << options.m_Stem << "[] = {\n";
            for (const TypeDeclaration* type : components)
            {
                const std::string id = MakeIdentifier(type->QualifiedName());
                std::string typeInfo = "nullptr";
                if (!IsMarkerOnly(*type))
                {
                    typeInfo = table ? "&TYPE_" + id : "&reflect::tmpl::TypeStorage<Descriptor_" + id + ">::INFO";
                }
                EmitComponentRow(writer, *type, id, typeInfo);
            }
            writer << "};\n";
        }
        writer << "} // namespace\n";
        writer << "\n";
    }
    if (!model.m_Types.empty())
    {
        writer << "#if defined(__clang__)\n";
        writer << "#pragma clang diagnostic pop\n";
        writer << "#elif defined(__GNUC__)\n";
        writer << "#pragma GCC diagnostic pop\n";
        writer << "#endif\n";
        writer << "\n";
    }

    // A file without tagged declarations still gets its function (the registry file calls every input's); its
    // parameter is unnamed, so the empty body needs no unused-variable marker.
    const std::string target = MakeIdentifier(options.m_Target);
    const bool empty = ids.empty() && untypedRecords.empty() && typed.m_Registrations.empty();
    const char* parameter =
        empty ? "reflect::Registry& /*registry: no tagged declarations in this file*/" : "reflect::Registry& registry";
    writer << "void MetaRegisterFile_" << target << "_" << options.m_Stem << "(" << parameter << ")\n";
    writer << "{\n";
    for (const std::string& id : ids)
    {
        if (table)
        {
            writer << "    reflect::AddType(registry, &TYPE_" << id << ");\n";
        }
        else
        {
            writer << "    reflect::AddType(registry, &reflect::tmpl::TypeStorage<Descriptor_" << id << ">::INFO);\n";
        }
    }
    if (!untypedRecords.empty())
    {
        writer << "    reflect::AddRecords(registry, RECORDS_" << options.m_Stem << ", "
               << static_cast<uint64_t>(untypedRecords.size()) << ");\n";
    }
    for (const TypedTableRegistration& registration : typed.m_Registrations)
    {
        writer << "    reflect::AddTypedRecords(registry, " << Quote(registration.m_Kind) << ", " << registration.m_Table
               << ", " << static_cast<uint64_t>(registration.m_Count) << ", sizeof(" << registration.m_RowType << "));\n";
    }
    writer << "}\n";
    if (options.m_EmitComponents)
    {
        // Every file of a COMPONENTS run has this function (the registry file calls every input's), empty or not.
        writer << "\n";
        writer << "std::span<const entities::ComponentRow> MetaComponentRowsFile_" << target << "_" << options.m_Stem << "()\n";
        writer << "{\n";
        if (components.empty())
        {
            writer << "    return {};\n";
        }
        else
        {
            writer << "    return COMPONENT_ROWS_" << options.m_Stem << ";\n";
        }
        writer << "}\n";
    }
    return std::move(writer.m_Out);
}

std::string EmitSystemsFile(const FileModel& model, const EmitOptions& options)
{
    Writer writer;
    const std::string target = MakeIdentifier(options.m_Target);
    const std::string function = "MetaRegisterSystemsFile_" + target + "_" + options.m_Stem;
    writer << "// " << options.m_Stem << ".systems.inl - generated by " << TOOL_VERSION << " from " << options.m_SourcePath
           << ". Do not edit.\n";
    writer << "// Included by " << options.m_SourcePath << " after its last tagged system, so the chunk functions call\n";
    writer << "// the systems directly (the compiler may inline them; systems in an anonymous namespace work).\n";
    writer << "// MetaRegisterSystem_<name>(schedule) registers one system; " << function << "\n";
    writer << "// registers all of them in file order and is called by MetaRegisterSystems_" << target << ".\n";
    writer << "#include <entities/SystemRaw.h>\n";
    writer << "\n";
    writer << "#include <iterator>\n";
    writer << "#include <type_traits>\n";
    // Consecutive systems of one namespace share one namespace block and one registration function (in file order).
    std::vector<std::string> groups;  // the qualified names of the group functions, in order
    size_t first = 0;
    while (first < model.m_Systems.size())
    {
        const std::string& space = model.m_Systems[first].m_Namespace;
        size_t last = first;
        while (last < model.m_Systems.size() && model.m_Systems[last].m_Namespace == space)
        {
            ++last;
        }
        const std::string group = "MetaRegisterSystems_" + options.m_Stem + "_" + std::to_string(groups.size());
        groups.push_back(space.empty() ? group : space + "::" + group);
        writer << "\n";
        if (!space.empty())
        {
            writer << "namespace " << space << "\n";
            writer << "{\n";
        }
        writer << "namespace\n";
        writer << "{\n";
        for (size_t i = first; i < last; ++i)
        {
            if (IsUnusedSystem(model.m_Systems[i]))
            {
                writer << "// ---- " << model.m_Systems[i].m_Name << ": .Unused = true, not generated\n";
                continue;
            }
            EmitSystem(writer, model.m_Systems[i]);
            // One registration function per system, so an author who must interleave generated and template systems
            // (registration order is the serial-equivalent order) can include this file before the registration code
            // and call them in the order written there, instead of the target's function.
            EmitSystemRegistration(writer, model.m_Systems[i]);
            writer << "\n";
        }
        bool anyRegistered = false;
        for (size_t i = first; i < last; ++i)
        {
            anyRegistered |= !IsUnusedSystem(model.m_Systems[i]);
        }
        writer << "void " << group << "(entities::Schedule& " << (anyRegistered ? "schedule" : "/*schedule: every system unused*/")
               << ")\n";
        writer << "{\n";
        for (size_t i = first; i < last; ++i)
        {
            if (!IsUnusedSystem(model.m_Systems[i]))
            {
                writer << "    MetaRegisterSystem_" << model.m_Systems[i].m_Name << "(schedule);\n";
            }
        }
        writer << "}\n";
        writer << "} // namespace\n";
        if (!space.empty())
        {
            writer << "} // namespace " << space << "\n";
        }
        first = last;
    }
    writer << "\n";
    writer << "void " << function << "(entities::Schedule& schedule);\n";
    writer << "void " << function << "(entities::Schedule& " << (groups.empty() ? "/*schedule: no tagged systems*/" : "schedule")
           << ")\n";
    writer << "{\n";
    for (const std::string& group : groups)
    {
        writer << "    " << group << "(schedule);\n";
    }
    writer << "}\n";
    return std::move(writer.m_Out);
}

namespace
{
// The last name of a type as written (`ui::Position` gives `Position`).
std::string LastName(const std::string& type)
{
    const size_t colon = type.rfind("::");
    return colon == std::string::npos ? type : type.substr(colon + 2);
}

// How a group member's type is spelled inside the row. When the member has the same name as its type (a type without a
// Component, Singleton or Tag suffix: `const Totals& Totals;`) the class would use a name and then redeclare it, which GCC
// rejects ("changes meaning"), so such a type is spelled through an alias declared before the struct.
std::string RowTypeSpelling(const SystemDeclaration& system, const SystemAccessEntry& entry)
{
    return LastName(entry.m_Type) == entry.m_Member ? system.m_Name + "Row_" + entry.m_Member : entry.m_Type;
}

// The members of one group of the row. A required component is a reference (the data exists), an optional one a pointer
// (null when absent), OptHas a bool; Add, Remove and Destroy are functions that stage into the command buffer.
void EmitRowGroup(Writer& writer, const SystemDeclaration& system, const std::string& group)
{
    std::vector<const SystemAccessEntry*> entries;
    for (const SystemAccessEntry& entry : system.m_AccessEntries)
    {
        if (entry.m_List == group)
        {
            entries.push_back(&entry);
        }
    }
    if (entries.empty())
    {
        return;
    }
    const bool isStaged = group == "Add" || group == "Remove" || group == "Destroy";
    writer << "    struct " << group << "Group\n";
    writer << "    {\n";
    if (isStaged)
    {
        writer << "        entities::CommandBuffer* m_Buffer = nullptr;  // this chunk's own buffer: applied at the next sync point\n";
        writer << "        entities::EntityHandle m_Entity;\n";
    }
    if (group == "Destroy")
    {
        writer << "        void Self() const  // stages the destroy of this row's entity\n";
        writer << "        {\n";
        writer << "            m_Buffer->DestroyEntity(m_Entity);\n";
        writer << "        }\n";
    }
    for (const SystemAccessEntry* entry : entries)
    {
        const std::string type = RowTypeSpelling(system, *entry);
        if (group == "Read" || group == "ReadSingleton")
        {
            writer << "        const " << type << "& " << entry->m_Member << ";\n";
        }
        else if (group == "Write" || group == "WriteSingleton")
        {
            writer << "        " << type << "& " << entry->m_Member << ";\n";
        }
        else if (group == "OptRead")
        {
            writer << "        const " << type << "* " << entry->m_Member << ";  // null when this row's entity lacks it\n";
        }
        else if (group == "OptWrite")
        {
            writer << "        " << type << "* " << entry->m_Member << ";  // null when absent; never adds it\n";
        }
        else if (group == "OptHas")
        {
            writer << "        bool " << entry->m_Member << ";\n";
        }
        else if (group == "Add")
        {
            writer << "        " << type << "& " << entry->m_Member << "() const  // stages the add; fill the returned value in place\n";
            writer << "        {\n";
            writer << "            return m_Buffer->AddInPlace<" << type << ">(m_Entity);\n";
            writer << "        }\n";
        }
        else if (group == "Remove")
        {
            writer << "        void " << entry->m_Member << "() const  // stages the remove\n";
            writer << "        {\n";
            writer << "            m_Buffer->Remove<" << type << ">(m_Entity);\n";
            writer << "        }\n";
        }
    }
    writer << "    };\n";
}
}  // namespace

std::string EmitAccessFile(const FileModel& model, const EmitOptions& options)
{
    Writer writer;
    writer << "// " << options.m_Stem << ".access.inl - generated by " << TOOL_VERSION << " from " << options.m_SourcePath
           << ". Do not edit.\n";
    writer << "// The row struct of every system of " << options.m_SourcePath << " tagged .AccessStruct = true: what the\n";
    writer << "// system declared and nothing else (engine/entities/README.md, \"Row systems\"). Included by " << options.m_SourcePath << "\n";
    writer << "// before its systems; " << options.m_Stem << ".systems.inl makes one per row and calls the system.\n";
    writer << "#pragma once\n";
    bool any = false;
    for (const SystemDeclaration& system : model.m_Systems)
    {
        any |= system.IsAccessStruct();
    }
    if (!any)
    {
        return std::move(writer.m_Out);
    }
    writer << "\n";
    writer << "#include <entities/CommandBuffer.h>\n";
    writer << "#include <entities/ComponentCategory.h>\n";
    for (const SystemDeclaration& system : model.m_Systems)
    {
        if (!system.IsAccessStruct())
        {
            continue;
        }
        const std::string& name = system.m_Name;
        writer << "\n";
        if (!system.m_Namespace.empty())
        {
            writer << "namespace " << system.m_Namespace << "\n";
            writer << "{\n";
        }
        writer << "// From the //[[meta::system]] tag of " << system.QualifiedName() << ".\n";
        std::set<std::string> aliased;
        for (const SystemAccessEntry& entry : system.m_AccessEntries)
        {
            const std::string spelling = entry.m_Type.empty() ? std::string() : RowTypeSpelling(system, entry);
            if (spelling != entry.m_Type && aliased.insert(spelling).second)
            {
                writer << "using " << spelling << " = " << entry.m_Type << ";\n";
            }
        }
        writer << "struct " << name << "Row\n";
        writer << "{\n";
        // One group per declared list, so an undeclared access is not a member: `row.Add.Shield()` of an undeclared Shield is
        // 'Shield': is not a member of 'AddGroup' on the call line, with no template involved.
        for (const char* group : ROW_GROUPS)
        {
            EmitRowGroup(writer, system, group);
        }
        writer << "\n";
        for (const char* group : ROW_GROUPS)
        {
            const std::string groupName = group;
            for (const SystemAccessEntry& entry : system.m_AccessEntries)
            {
                if (entry.m_List == groupName)
                {
                    writer << "    " << groupName << "Group " << groupName << ";\n";
                    break;
                }
            }
        }
        writer << "    entities::EntityHandle m_Entity;  // always readable, needs no declaration\n";
        writer << "    entities::EntityHandle Entity() const\n";
        writer << "    {\n";
        writer << "        return m_Entity;\n";
        writer << "    }\n";
        writer << "};\n";
        // The category of each listed type (engine/entities/ComponentCategory.h): metagen reads one file at a time and does not
        // know what another header marked, so the compiler compares. An unmarked type passes, as in Access<...>.
        for (const SystemAccessEntry& entry : system.m_AccessEntries)
        {
            if (entry.m_List == "Destroy")
            {
                continue;
            }
            const std::string category = "entities::COMPONENT_CATEGORY<" + entry.m_Type + ">";
            std::string condition;
            std::string need;
            if (entry.m_List == "Write" || entry.m_List == "Read" || entry.m_List == "OptRead" || entry.m_List == "OptWrite")
            {
                condition = category + " != entities::ComponentCategory::TAG && " + category + " != entities::ComponentCategory::SINGLETON";
                need = "needs an ENTITIES_COMPONENT()";
            }
            else if (IsSingletonList(entry))
            {
                condition = category + " != entities::ComponentCategory::DATA && " + category + " != entities::ComponentCategory::TAG";
                need = "needs an ENTITIES_SINGLETON()";
            }
            else
            {
                condition = category + " != entities::ComponentCategory::SINGLETON";
                need = "needs an ENTITIES_COMPONENT() or an ENTITIES_TAG()";
            }
            writer << "static_assert(" << condition << ", "
                   << Quote(system.m_Name + ": ." + entry.m_List + " = { " + entry.m_Type + " } " + need) << ");\n";
        }
        if (!system.m_Namespace.empty())
        {
            writer << "} // namespace " << system.m_Namespace << "\n";
        }
    }
    return std::move(writer.m_Out);
}

std::string EmitRegistry(
    std::string_view target,
    const std::vector<std::string>& stems,
    bool emitComponents,
    const std::vector<std::string>& systemStems
)
{
    const std::string id = MakeIdentifier(target);
    Writer writer;
    writer << "// " << id << ".registry.meta.cpp - generated by " << TOOL_VERSION << ". Do not edit.\n";
    writer << "// Rewritten only when files are added to or removed from the target.\n";
    if (emitComponents)
    {
        writer << "#include <entities/ComponentRow.h>\n";
    }
    if (!systemStems.empty())
    {
        writer << "#include <entities/SystemRaw.h>\n";
    }
    writer << "#include <reflect/Registry.h>\n";
    writer << "\n";
    for (const std::string& stem : stems)
    {
        writer << "void MetaRegisterFile_" << id << "_" << stem << "(reflect::Registry& registry);\n";
    }
    writer << "\n";
    writer << "void MetaRegister_" << id << "(reflect::Registry& registry);\n";
    const char* parameter = stems.empty() ? "reflect::Registry& /*registry*/" : "reflect::Registry& registry";
    writer << "void MetaRegister_" << id << "(" << parameter << ")\n";
    writer << "{\n";
    for (const std::string& stem : stems)
    {
        writer << "    MetaRegisterFile_" << id << "_" << stem << "(registry);\n";
    }
    writer << "}\n";
    if (emitComponents)
    {
        // Rows are registered file by file in the sorted file order, so the indices they get are the same every run.
        writer << "\n";
        for (const std::string& stem : stems)
        {
            writer << "std::span<const entities::ComponentRow> MetaComponentRowsFile_" << id << "_" << stem << "();\n";
        }
        writer << "\n";
        writer << "ENTITIES_DECLARE_COMPONENT_MODULE(" << id << ");\n";
        writer << "ENTITIES_DECLARE_COMPONENT_MODULE(" << id << ")\n";
        writer << "{\n";
        writer << "    bool isOk = true;\n";
        for (const std::string& stem : stems)
        {
            writer << "    isOk &= entities::RegisterComponents(world, MetaComponentRowsFile_" << id << "_" << stem << "());\n";
        }
        writer << "    return isOk;\n";
        writer << "}\n";
    }
    if (!systemStems.empty())
    {
        // Systems are registered file by file in the order of metagen_target's SYSTEMS list, and inside a file in tag
        // order: registration order is the serial-equivalent order of the schedule, so it is kept as written.
        writer << "\n";
        for (const std::string& stem : systemStems)
        {
            writer << "void MetaRegisterSystemsFile_" << id << "_" << stem << "(entities::Schedule& schedule);\n";
        }
        writer << "\n";
        writer << "ENTITIES_DECLARE_SYSTEM_MODULE(" << id << ");\n";
        writer << "ENTITIES_DECLARE_SYSTEM_MODULE(" << id << ")\n";
        writer << "{\n";
        for (const std::string& stem : systemStems)
        {
            writer << "    MetaRegisterSystemsFile_" << id << "_" << stem << "(schedule);\n";
        }
        writer << "}\n";
    }
    return std::move(writer.m_Out);
}
bool IsComponent(const TypeDeclaration& type)
{
    return type.m_EntityCategory == "DATA" || type.m_EntityCategory == "TAG";
}

std::string ComponentSuffixWarning(const TypeDeclaration& type)
{
    if (type.m_EntityCategory.empty())
    {
        return {};
    }
    const std::string& name = type.m_Name;
    auto endsWith = [&](std::string_view suffix)
    {
        return name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    // The name without a suffix of another category, so the advice reads VelocityComponent and not VelocityTagComponent.
    std::string base = name;
    for (std::string_view suffix : { std::string_view("Component"), std::string_view("Tag"), std::string_view("Singleton") })
    {
        if (endsWith(suffix))
        {
            base = name.substr(0, name.size() - suffix.size());
        }
    }
    if (type.m_EntityCategory == "DATA" && !endsWith("Component"))
    {
        return "ENTITIES_COMPONENT() " + type.QualifiedName() + ": name it " + base + "Component";
    }
    if (type.m_EntityCategory == "TAG" && !endsWith("Tag"))
    {
        return "ENTITIES_TAG() " + type.QualifiedName() + ": name it " + base + "Tag";
    }
    if (type.m_EntityCategory == "SINGLETON" && !endsWith("Singleton"))
    {
        return "ENTITIES_SINGLETON() " + type.QualifiedName() + ": name it " + base + "Singleton";
    }
    return {};
}

bool IsMarkerOnly(const TypeDeclaration& type)
{
    return !type.m_EntityCategory.empty() && type.m_Attributes.empty();
}

std::string EmitCategoryFile(const FileModel& model, const EmitOptions& options)
{
    Writer writer;
    writer << "// " << options.m_Stem << ".category.inl - generated by " << TOOL_VERSION << " from " << options.m_SourcePath
           << ". Do not edit.\n";
    writer << "// The entity store category of every type of " << options.m_SourcePath
           << " marked ENTITIES_COMPONENT() / ENTITIES_TAG() / ENTITIES_SINGLETON() (engine/entities/ComponentCategory.h).\n";
    writer << "// Included as the last line of that header, at global scope, so every file that sees the types sees the\n";
    writer << "// constants, and Read<T> / Write<T> / ReadSingleton<T> (engine/entities/Access.h) check them.\n";
    writer << "#pragma once\n";
    bool anyMarker = false;
    for (const TypeDeclaration& type : model.m_Types)
    {
        anyMarker |= !type.m_EntityCategory.empty();
    }
    if (!anyMarker)
    {
        return std::move(writer.m_Out);
    }
    writer << "\n";
    writer << "#include <entities/ComponentCategory.h>\n";
    writer << "\n";
    writer << "#include <type_traits>\n";
    for (const TypeDeclaration& type : model.m_Types)
    {
        if (type.m_EntityCategory.empty())
        {
            continue;
        }
        const std::string qualified = "::" + type.QualifiedName();
        const std::string marker = type.m_EntityCategory == "DATA" ? "ENTITIES_COMPONENT()" : type.m_EntityCategory == "TAG" ? "ENTITIES_TAG()" : "ENTITIES_SINGLETON()";
        writer << "\n";
        writer << "template <>\n";
        writer << "inline constexpr entities::ComponentCategory entities::COMPONENT_CATEGORY<" << qualified
               << "> = entities::ComponentCategory::" << type.m_EntityCategory << ";\n";
        writer << "static_assert(std::is_aggregate_v<" << qualified << ">, "
               << Quote(marker + " " + type.QualifiedName() + " must stay an aggregate (no constructor): it is created as " +
                        type.m_Name + (type.m_EntityCategory == "TAG" ? "{}" : "{ .member = value }"))
               << ");\n";
    }
    return std::move(writer.m_Out);
}

std::string EmitHlslHeader(std::string_view target, const std::vector<HlslStruct>& structs)
{
    Writer writer;
    writer << "// " << MakeIdentifier(target) << " GPU structs - generated by " << TOOL_VERSION << ". Do not edit.\n";
    writer << "// One struct per //[[meta::struct[.Hlsl = true]]] C++ struct; the C++ side static_asserts the same offsets and size.\n";
    writer << "#ifndef PRISMLAB_GENERATED_GPU_STRUCTS\n";
    writer << "#define PRISMLAB_GENERATED_GPU_STRUCTS\n";
    for (const HlslStruct& item : structs)
    {
        writer << "\n// C++: " << item.m_QualifiedName << "\n";
        writer << item.m_Source;
    }
    writer << "\n#endif\n";
    return std::move(writer.m_Out);
}

std::string EmitComponentNatvis(std::string_view target, const std::vector<ComponentName>& components)
{
    // MSVC's std::vector keeps its pointers in _Mypair._Myval2; natvis cannot call size(), so the expressions use them.
    const std::string ids = "m_ColumnIds._Mypair._Myval2";
    const std::string offsets = "m_ColumnOffsets._Mypair._Myval2";
    Writer writer;
    writer << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n";
    writer << "<!-- " << MakeIdentifier(target) << ".components.natvis - generated by " << TOOL_VERSION
           << ". Do not edit. -->\n";
    writer << "<!-- entities::Archetype: every data column as a typed array of m_Count rows, picked by the column's component id. -->\n";
    writer << "<AutoVisualizer xmlns=\"http://schemas.microsoft.com/vstudio/debugger/natvis/2010\">\n";
    writer << "  <Type Name=\"entities::Archetype\">\n";
    writer << "    <DisplayString>{m_DebugName} ({m_Count} rows)</DisplayString>\n";
    writer << "    <Expand>\n";
    writer << "      <Item Name=\"[rows]\">m_Count</Item>\n";
    writer << "      <Item Name=\"[entities]\">(entities::EntityHandle*)m_Block,[m_Count]</Item>\n";
    writer << "      <CustomListItems>\n";
    writer << "        <Variable Name=\"column\" InitialValue=\"0\"/>\n";
    writer << "        <Variable Name=\"columnCount\" InitialValue=\"" << ids << "._Mylast - " << ids << "._Myfirst\"/>\n";
    writer << "        <Loop Condition=\"column &lt; columnCount\">\n";
    for (const ComponentName& component : components)
    {
        char id[16];  // plain hex: the natvis expression evaluator is not a C++ compiler, so no literal suffix
        std::snprintf(id, sizeof(id), "0x%08x", static_cast<unsigned>(component.m_Id));
        writer << "          <If Condition=\"" << ids << "._Myfirst[column] == " << id << "\">\n";
        writer << "            <Item Name=\"" << component.m_QualifiedName << "\">(" << component.m_QualifiedName
               << "*)(m_Block + " << offsets << "._Myfirst[column]),[m_Count]</Item>\n";
        writer << "          </If>\n";
    }
    writer << "          <Exec>column++</Exec>\n";
    writer << "        </Loop>\n";
    writer << "      </CustomListItems>\n";
    writer << "      <Item Name=\"[column ids]\">m_ColumnIds</Item>\n";
    writer << "      <Item Name=\"[tags]\">m_Tags</Item>\n";
    writer << "    </Expand>\n";
    writer << "  </Type>\n";
    writer << "</AutoVisualizer>\n";
    return std::move(writer.m_Out);
}
}  // namespace metagen
