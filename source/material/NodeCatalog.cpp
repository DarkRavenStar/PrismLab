// source/material/NodeCatalog.cpp
// Builds the Catalogue from reflect::Record rows ("@node" records of nodes/*.meta); every problem is one error line.
#include <cstdlib>
#include <cstring>

#include <material/NodeCatalog.h>
#include <reflect/Registry.h>

#ifndef PRISMLAB_MATERIAL_NO_CATALOG
REFLECT_DECLARE_MODULE(prismlab_material);
#endif

namespace material
{
namespace
{
constexpr Op PASS_THROUGH_OP =
    Op::STRING_COUNT; // output = input 0 (Value, Rgb): an unlinked input becomes an editable parameter

struct OpKeyword
{
    const char* m_Keyword;
    Op m_Op;
    u32 m_Immediate;
};

const OpKeyword OP_KEYWORDS[] = {
    { "pass", PASS_THROUGH_OP, 0 },  { "attr", Op::ATTRIBUTE, 0 },      { "add", Op::ADD, 0 },
    { "sub", Op::SUBTRACT, 0 },      { "mul", Op::MULTIPLY, 0 },        { "div", Op::DIVIDE, 0 },
    { "pow", Op::POWER, 0 },         { "saturate", Op::SATURATE, 0 },   { "mix", Op::MIX, 0 },
    { "dot", Op::DOT, 0 },           { "normalize", Op::NORMALIZE, 0 }, { "combine3", Op::COMBINE_XYZ, 0 },
    { "extract_x", Op::EXTRACT, 0 }, { "extract_y", Op::EXTRACT, 1 },   { "extract_z", Op::EXTRACT, 2 },
    { "call", Op::CALL, 0 },         { "surface", Op::SURFACE, 0 },     { "output", Op::OUTPUT, 0 },
    { "texture", Op::TEXTURE, 0 },
};

const char* const ATTRIBUTE_NAMES[] = { "uv", "normal", "position", "view" };
const char* const BUILTIN_NAMES[] = { "checker", "fresnel_schlick" }; // the `cpu` names; Builtin order
const char* const SOCKET_TYPE_NAMES[] = { "float", "vec2", "vec3", "color", "surface" };

void ReportRecordError(std::string* errors, const reflect::Record& record, const std::string& message)
{
    if (errors)
    {
        *errors += std::string(record.m_SourceFile) + ":" + std::to_string(record.m_Line) + ": node " + record.m_Name +
                   ": " + message + "\n";
    }
}

bool ParseSocketType(const char* text, SocketType& out)
{
    for (u32 i = 0; i < static_cast<u32>(SocketType::STRING_COUNT); ++i)
    {
        if (std::strcmp(text, SOCKET_TYPE_NAMES[i]) == 0)
        {
            out = static_cast<SocketType>(i);
            return true;
        }
    }
    return false;
}

bool ParseAttribute(std::string_view text, Attribute& out)
{
    for (u32 i = 0; i < static_cast<u32>(Attribute::STRING_COUNT); ++i)
    {
        if (text == ATTRIBUTE_NAMES[i])
        {
            out = static_cast<Attribute>(i);
            return true;
        }
    }
    return false;
}

// Appends the sockets of one list entry; returns false (with an error) on a bad type or default.
bool AddSockets(
    NodeCatalog& catalog,
    const reflect::Record& record,
    const reflect::MetaValue* list,
    bool isInputList,
    std::string* errors
)
{
    if (!list)
    {
        return true;
    }
    if (list->m_Type != reflect::MetaValueType::LIST)
    {
        ReportRecordError(errors, record, isInputList ? "inputs must be a list" : "outputs must be a list");
        return false;
    }
    SocketTable& sockets = catalog.m_Sockets;
    for (u32 i = 0; i < list->m_ItemCount; ++i)
    {
        const reflect::MetaValue& item = list->m_Items[i];
        SocketType type = SocketType::FLOAT;
        if (item.m_Key[0] == '\0' || !ParseSocketType(item.m_Text, type))
        {
            ReportRecordError
            (
                errors,
                record,
                std::string("socket '") + item.m_Key + "' has unknown type '" + item.m_Text +
                    "' (float, vec2, vec3, color, surface)"
            );
            return false;
        }
        DefaultType defaultType = type == SocketType::SURFACE ? DefaultType::LINK_REQUIRED : DefaultType::VALUE;
        Vec4 value;
        Attribute attribute = Attribute::UV;
        const std::string_view defaultText = item.m_Default;
        if (!isInputList && !defaultText.empty())
        {
            ReportRecordError(errors, record, std::string("output '") + item.m_Key + "' cannot have a default");
            return false;
        }
        if (defaultText.substr(0, 5) == "attr.")
        {
            if (!ParseAttribute(defaultText.substr(5), attribute))
            {
                ReportRecordError(errors, record, std::string("unknown attribute default '") + item.m_Default + "'");
                return false;
            }
            defaultType = DefaultType::ATTRIBUTE;
        }
        else if (!defaultText.empty())
        {
            char* end = nullptr;
            const f32 parsedNumber = std::strtof(item.m_Default, &end);
            if (end == item.m_Default || *end != '\0' || type == SocketType::SURFACE)
            {
                ReportRecordError
                (
                    errors,
                    record,
                    std::string("bad default '") + item.m_Default + "' for socket '" + item.m_Key + "'"
                );
                return false;
            }
            value = { parsedNumber, parsedNumber, parsedNumber, parsedNumber };
        }
        sockets.m_Name.emplace_back(item.m_Key);
        sockets.m_Type.push_back(type);
        sockets.m_DefaultType.push_back(defaultType);
        sockets.m_Default.push_back(value);
        sockets.m_Attribute.push_back(attribute);
        sockets.m_Op.push_back(PASS_THROUGH_OP);
        sockets.m_Immediate.push_back(0);
        sockets.m_MaterialXName.emplace_back();
    }
    return true;
}

const OpKeyword* FindOpKeyword(const char* name)
{
    for (const OpKeyword& op : OP_KEYWORDS)
    {
        if (std::strcmp(op.m_Keyword, name) == 0)
        {
            return &op;
        }
    }
    return nullptr;
}

const char* EntryText(const reflect::Record& record, const char* key)
{
    const reflect::MetaValue* entry = reflect::FindEntry(record, key);
    return entry && entry->m_Type != reflect::MetaValueType::LIST && entry->m_Type != reflect::MetaValueType::OBJECT
               ? entry->m_Text
               : "";
}

constexpr const char* MATERIALX_FORM_KEYWORDS[] = {
    "none",     "constant", "texcoord", "geometry", "direct",  "clamp",
    "separate", "image",    "checker",  "fresnel",  "surface", "output",
};
static_assert(
    sizeof(MATERIALX_FORM_KEYWORDS) / sizeof(MATERIALX_FORM_KEYWORDS[0]) ==
    static_cast<size_t>(MaterialXForm::STRING_COUNT)
);

// Reads the `mtlx*` entries of a record: category, type, form and the per-socket MaterialX names (see nodes/*.meta).
bool AddMaterialX(
    NodeCatalog& catalog,
    const reflect::Record& record,
    u32 inputBegin,
    u32 inputCount,
    u32 outputBegin,
    u32 outputCount,
    std::string* errors
)
{
    const char* category = EntryText(record, "mtlx");
    MaterialXForm form = MaterialXForm::NONE;
    if (category[0] != '\0')
    {
        const char* formText = EntryText(record, "mtlx_form");
        bool isFormFound = false;
        for (u32 i = 1; i < static_cast<u32>(MaterialXForm::STRING_COUNT); ++i)
        {
            if (std::strcmp(formText, MATERIALX_FORM_KEYWORDS[i]) == 0)
            {
                form = static_cast<MaterialXForm>(i);
                isFormFound = true;
            }
        }
        if (!isFormFound || EntryText(record, "mtlx_type")[0] == '\0')
        {
            ReportRecordError(errors, record, "`mtlx` needs `mtlx_form` (constant, direct, ...) and `mtlx_type`");
            return false;
        }
    }
    const char* const listKeys[2] = { "mtlx_inputs", "mtlx_outputs" };
    const u32 begins[2] = { inputBegin, outputBegin };
    const u32 counts[2] = { inputCount, outputCount };
    for (u32 pass = 0; pass < 2; ++pass)
    {
        const reflect::MetaValue* list = reflect::FindEntry(record, listKeys[pass]);
        for (u32 i = 0; list && i < list->m_ItemCount; ++i)
        {
            bool isFound = false;
            for (u32 s = begins[pass]; s < begins[pass] + counts[pass]; ++s)
            {
                if (catalog.m_Sockets.m_Name[s] == list->m_Items[i].m_Key)
                {
                    catalog.m_Sockets.m_MaterialXName[s] = list->m_Items[i].m_Text;
                    isFound = true;
                }
            }
            if (!isFound)
            {
                ReportRecordError
                (
                    errors,
                    record,
                    std::string(listKeys[pass]) + " names unknown socket '" + list->m_Items[i].m_Key + "'"
                );
                return false;
            }
        }
        if (form == MaterialXForm::DIRECT || form == MaterialXForm::SURFACE)
        {
            for (u32 s = begins[pass]; s < begins[pass] + counts[pass] && pass == 0; ++s)
            {
                if (catalog.m_Sockets.m_MaterialXName[s].empty())
                {
                    ReportRecordError
                    (
                        errors,
                        record,
                        "`mtlx_inputs` must name input '" + catalog.m_Sockets.m_Name[s] + "'"
                    );
                    return false;
                }
            }
        }
    }
    catalog.m_MaterialXCategory.emplace_back(category);
    catalog.m_MaterialXType.emplace_back(EntryText(record, "mtlx_type"));
    catalog.m_MaterialXForm.push_back(form);
    return true;
}

bool AddNodeType(NodeCatalog& catalog, const reflect::Record& record, std::string* errors)
{
    const u32 inputBegin = static_cast<u32>(catalog.m_Sockets.m_Name.size());
    if (!AddSockets(catalog, record, reflect::FindEntry(record, "inputs"), true, errors))
    {
        return false;
    }
    const u32 outputBegin = static_cast<u32>(catalog.m_Sockets.m_Name.size());
    if (!AddSockets(catalog, record, reflect::FindEntry(record, "outputs"), false, errors))
    {
        return false;
    }
    const u32 outputEnd = static_cast<u32>(catalog.m_Sockets.m_Name.size());
    const u32 inputCount = outputBegin - inputBegin;
    const u32 outputCount = outputEnd - outputBegin;

    // One op for the node, or one per output (`ops: [...]`).
    std::vector<const OpKeyword*> ops;
    if (const reflect::MetaValue* list = reflect::FindEntry(record, "ops"))
    {
        for (u32 i = 0; i < list->m_ItemCount; ++i)
        {
            ops.push_back(FindOpKeyword(list->m_Items[i].m_Text));
            if (!ops.back())
            {
                ReportRecordError(errors, record, std::string("unknown op '") + list->m_Items[i].m_Text + "'");
                return false;
            }
        }
        if (ops.size() != outputCount)
        {
            ReportRecordError(errors, record, "`ops` needs one op per output");
            return false;
        }
    }
    else
    {
        const OpKeyword* op = FindOpKeyword(EntryText(record, "op"));
        if (!op)
        {
            ReportRecordError(errors, record, std::string("unknown or missing op '") + EntryText(record, "op") + "'");
            return false;
        }
        ops.assign(outputCount > 0 ? outputCount : 1, op);
    }

    u32 immediate = 0;
    const Op nodeOp = ops[0]->m_Op;
    if (nodeOp == Op::ATTRIBUTE)
    {
        Attribute attribute = Attribute::UV;
        if (!ParseAttribute(EntryText(record, "attr"), attribute))
        {
            ReportRecordError
            (
                errors,
                record,
                std::string("op attr needs `attr: uv|normal|position|view`, found '") + EntryText(record, "attr") + "'"
            );
            return false;
        }
        immediate = static_cast<u32>(attribute);
    }
    else if (nodeOp == Op::CALL)
    {
        u32 found = INVALID_TYPE;
        for (u32 i = 0; i < static_cast<u32>(Builtin::STRING_COUNT); ++i)
        {
            if (std::strcmp(EntryText(record, "cpu"), BUILTIN_NAMES[i]) == 0)
            {
                found = i;
            }
        }
        if (found == INVALID_TYPE || EntryText(record, "hlsl")[0] == '\0')
        {
            ReportRecordError
            (
                errors,
                record,
                std::string("op call needs `cpu:` naming a builtin (checker, fresnel_schlick) and `hlsl:`; found cpu '"
                ) + EntryText(record, "cpu") +
                    "'"
            );
            return false;
        }
        immediate = found;
    }
    // Shape checks per op: the lowering relies on them.
    const SocketType* types = catalog.m_Sockets.m_Type.data();
    bool isShapeValid = true;
    switch (nodeOp)
    {
        case Op::OUTPUT:
            isShapeValid = inputCount == 1 && outputCount == 0 && types[inputBegin] == SocketType::SURFACE;
            break;
        case Op::SURFACE:
            isShapeValid =
                inputCount == SURFACE_FIELD_COUNT && outputCount == 1 && types[outputBegin] == SocketType::SURFACE;
            break;
        case Op::ATTRIBUTE:
            isShapeValid = inputCount == 0 && outputCount == 1;
            break;
        case Op::STRING_COUNT: // pass
            isShapeValid = inputCount == 1 && outputCount == 1;
            break;
        case Op::MIX:
            isShapeValid = inputCount == 3 && outputCount == 1 && types[inputBegin] == SocketType::FLOAT;
            break;
        case Op::COMBINE_XYZ:
            isShapeValid = inputCount == 3 && outputCount == 1;
            break;
        case Op::SATURATE:
        case Op::NORMALIZE:
            isShapeValid = inputCount == 1 && outputCount == 1;
            break;
        case Op::EXTRACT:
            isShapeValid = inputCount == 1;
            break;
        case Op::CALL:
            isShapeValid = outputCount == 1;
            break;
        case Op::TEXTURE: // (uv, scale, slot) -> colour; Lower reads the slot as an immediate
            isShapeValid = inputCount == 3 && outputCount == 1 && types[inputBegin] == SocketType::VEC2 &&
                           types[inputBegin + 1] == SocketType::FLOAT && types[inputBegin + 2] == SocketType::FLOAT &&
                           types[outputBegin] == SocketType::COLOR;
            break;
        default:
            isShapeValid = inputCount == 2 && outputCount == 1;
            break;
    }
    if (!isShapeValid)
    {
        ReportRecordError
        (
            errors,
            record,
            std::string("socket count or types do not fit op '") + ops[0]->m_Keyword + "'"
        );
        return false;
    }
    for (u32 i = 0; i < outputCount; ++i)
    {
        catalog.m_Sockets.m_Op[outputBegin + i] = ops[i]->m_Op;
        catalog.m_Sockets.m_Immediate[outputBegin + i] = ops[i]->m_Op == Op::EXTRACT ? ops[i]->m_Immediate : immediate;
    }
    if (!AddMaterialX(catalog, record, inputBegin, inputCount, outputBegin, outputCount, errors))
    {
        return false;
    }
    catalog.m_Name.emplace_back(record.m_Name);
    catalog.m_Category.emplace_back(EntryText(record, "category"));
    catalog.m_Description.emplace_back(EntryText(record, "doc"));
    catalog.m_InputBegin.push_back(inputBegin);
    catalog.m_InputCount.push_back(inputCount);
    catalog.m_OutputBegin.push_back(outputBegin);
    catalog.m_OutputCount.push_back(outputCount);
    catalog.m_NodeOp.push_back(nodeOp);
    return true;
}
} // namespace

#ifdef PRISMLAB_MATERIAL_NO_CATALOG
bool RegisterNodeRecords(reflect::Registry& /*registry: this build has no generated records*/)
{
    return false;
}
#else
bool RegisterNodeRecords(reflect::Registry& registry)
{
    MetaRegister_prismlab_material(registry);
    return true;
}
#endif

bool BuildNodeCatalog(const reflect::Registry& registry, NodeCatalog& out, std::string* errors)
{
    out = NodeCatalog{};
    bool ok = true;
    for (const reflect::Record* record : reflect::FindRecords(registry, "node"))
    {
        if (FindNodeType(out, record->m_Name) != INVALID_TYPE)
        {
            ReportRecordError(errors, *record, "defined twice");
            ok = false;
            continue;
        }
        const size_t socketsBefore = out.m_Sockets.m_Name.size();
        if (!AddNodeType(out, *record, errors))
        {
            ok = false;
            // Drop the half-added sockets so the tables stay consistent.
            SocketTable& s = out.m_Sockets;
            s.m_Name.resize(socketsBefore);
            s.m_Type.resize(socketsBefore);
            s.m_DefaultType.resize(socketsBefore);
            s.m_Default.resize(socketsBefore);
            s.m_Attribute.resize(socketsBefore);
            s.m_Op.resize(socketsBefore);
            s.m_Immediate.resize(socketsBefore);
            s.m_MaterialXName.resize(socketsBefore);
        }
    }
    if (out.Count() == 0)
    {
        if (errors)
        {
            *errors += "no @node records registered (is MetaRegister_<target> called?)\n";
        }
        ok = false;
    }
    return ok;
}

u32 FindNodeType(const NodeCatalog& catalogue, std::string_view name)
{
    for (u32 i = 0; i < catalogue.Count(); ++i)
    {
        if (catalogue.m_Name[i] == name)
        {
            return i;
        }
    }
    return INVALID_TYPE;
}

ValueType ValueTypeOf(SocketType type)
{
    switch (type)
    {
        case SocketType::FLOAT:
            return ValueType::F1;
        case SocketType::VEC2:
            return ValueType::F2;
        case SocketType::VEC3:
        case SocketType::COLOR:
            return ValueType::F3;
        case SocketType::SURFACE:
            return ValueType::SURFACE;
        default:
            return ValueType::NONE;
    }
}

const char* SocketTypeName(SocketType type)
{
    return type < SocketType::STRING_COUNT ? SOCKET_TYPE_NAMES[static_cast<u32>(type)] : "?";
}

graph::Error AddMaterialNode(graph::Graph& graph, const NodeCatalog& catalogue, u32 kind, graph::NodeHandle* outNode)
{
    if (kind >= catalogue.Count())
    {
        return graph::Error::INVALID_ARGUMENT;
    }
    std::vector<graph::SocketTypeId> inputs;
    std::vector<graph::SocketTypeId> outputs;
    for (u32 i = 0; i < catalogue.m_InputCount[kind]; ++i)
    {
        inputs.push_back(static_cast<graph::SocketTypeId>(catalogue.m_Sockets.m_Type[catalogue.m_InputBegin[kind] + i])
        );
    }
    for (u32 i = 0; i < catalogue.m_OutputCount[kind]; ++i)
    {
        outputs.push_back(static_cast<graph::SocketTypeId>(catalogue.m_Sockets.m_Type[catalogue.m_OutputBegin[kind] + i]
        ));
    }
    return graph::AddNode(graph, { .m_Type = kind, .m_InputTypes = inputs, .m_OutputTypes = outputs }, outNode);
}

graph::TypeRules MakeTypeRules()
{
    graph::TypeRules rules = graph::MakeTypeRules(static_cast<u32>(SocketType::STRING_COUNT));
    auto allow = [&](SocketType from, SocketType to)
    {
        graph::AllowTypeConversion(rules, static_cast<graph::SocketTypeId>(from), static_cast<graph::SocketTypeId>(to));
    };
    allow(SocketType::FLOAT, SocketType::VEC2);
    allow(SocketType::FLOAT, SocketType::VEC3);
    allow(SocketType::FLOAT, SocketType::COLOR);
    allow(SocketType::COLOR, SocketType::VEC3);
    allow(SocketType::VEC3, SocketType::COLOR);
    return rules;
}
} // namespace material
