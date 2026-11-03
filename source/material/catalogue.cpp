// source/material/catalogue.cpp
// Builds the Catalogue from reflect::Record rows ("@node" records of nodes/*.meta); every problem is one error line.
#include <cstdlib>
#include <cstring>

#include <material/catalogue.h>
#include <reflect/Registry.h>

#ifndef PRISMLAB_MATERIAL_NO_CATALOGUE
REFLECT_DECLARE_MODULE(prismlab_material);
#endif

namespace material
{
namespace
{
constexpr Op PASS = Op::STRING_COUNT; // output = input 0 (Value, Rgb): an unlinked input becomes an editable parameter

struct OpName
{
    const char* m_Name;
    Op m_Op;
    u32 m_Imm;
};

const OpName kOps[] = {
    { "pass", PASS, 0 },
    { "attr", Op::ATTR, 0 },
    { "add", Op::ADD, 0 },
    { "sub", Op::SUB, 0 },
    { "mul", Op::MUL, 0 },
    { "div", Op::DIV, 0 },
    { "pow", Op::POW, 0 },
    { "saturate", Op::SATURATE, 0 },
    { "mix", Op::MIX, 0 },
    { "dot", Op::DOT, 0 },
    { "normalize", Op::NORMALIZE, 0 },
    { "combine3", Op::COMBINE3, 0 },
    { "extract_x", Op::EXTRACT, 0 },
    { "extract_y", Op::EXTRACT, 1 },
    { "extract_z", Op::EXTRACT, 2 },
    { "call", Op::CALL, 0 },
    { "surface", Op::SURFACE, 0 },
    { "output", Op::OUTPUT, 0 },
    { "texture", Op::TEXTURE, 0 },
};

const char* const kAttributes[] = { "uv", "normal", "position", "view" };
const char* const kBuiltins[] = { "checker", "fresnel_schlick" }; // the `cpu` names; Builtin order
const char* const kSocketTypes[] = { "float", "vec2", "vec3", "color", "surface" };

void Fail(std::string* errors, const reflect::Record& r, const std::string& message)
{
    if (errors)
    {
        *errors +=
            std::string(r.m_SourceFile) + ":" + std::to_string(r.m_Line) + ": node " + r.m_Name + ": " + message + "\n";
    }
}

bool ParseSocketType(const char* text, SocketType& out)
{
    for (u32 i = 0; i < static_cast<u32>(SocketType::STRING_COUNT); ++i)
    {
        if (std::strcmp(text, kSocketTypes[i]) == 0)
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
        if (text == kAttributes[i])
        {
            out = static_cast<Attribute>(i);
            return true;
        }
    }
    return false;
}

// Appends the sockets of one list entry; returns false (with an error) on a bad type or default.
bool AddSockets(
    Catalogue& c,
    const reflect::Record& r,
    const reflect::MetaValue* list,
    bool inputs,
    std::string* errors
)
{
    if (!list)
    {
        return true;
    }
    if (list->m_Kind != reflect::ValueKind::LIST)
    {
        Fail(errors, r, inputs ? "inputs must be a list" : "outputs must be a list");
        return false;
    }
    SocketTable& s = c.m_Sockets;
    for (u32 i = 0; i < list->m_ItemCount; ++i)
    {
        const reflect::MetaValue& item = list->m_Items[i];
        SocketType type = SocketType::FLOAT;
        if (item.m_Key[0] == '\0' || !ParseSocketType(item.m_Text, type))
        {
            Fail
            (
                errors,
                r,
                std::string("socket '") + item.m_Key + "' has unknown type '" + item.m_Text +
                    "' (float, vec2, vec3, color, surface)"
            );
            return false;
        }
        DefaultKind kind = type == SocketType::SURFACE ? DefaultKind::NONE : DefaultKind::VALUE;
        Vec4 value;
        Attribute attribute = Attribute::UV;
        const std::string_view def = item.m_Default;
        if (!inputs && !def.empty())
        {
            Fail(errors, r, std::string("output '") + item.m_Key + "' cannot have a default");
            return false;
        }
        if (def.substr(0, 5) == "attr.")
        {
            if (!ParseAttribute(def.substr(5), attribute))
            {
                Fail(errors, r, std::string("unknown attribute default '") + item.m_Default + "'");
                return false;
            }
            kind = DefaultKind::ATTRIBUTE;
        }
        else if (!def.empty())
        {
            char* end = nullptr;
            const f32 v = std::strtof(item.m_Default, &end);
            if (end == item.m_Default || *end != '\0' || type == SocketType::SURFACE)
            {
                Fail(errors, r, std::string("bad default '") + item.m_Default + "' for socket '" + item.m_Key + "'");
                return false;
            }
            value = { v, v, v, v };
        }
        s.m_Name.emplace_back(item.m_Key);
        s.m_Type.push_back(type);
        s.m_DefaultKind.push_back(kind);
        s.m_Default.push_back(value);
        s.m_Attribute.push_back(attribute);
        s.m_Op.push_back(PASS);
        s.m_Imm.push_back(0);
    }
    return true;
}

const OpName* FindOp(const char* name)
{
    for (const OpName& op : kOps)
    {
        if (std::strcmp(op.m_Name, name) == 0)
        {
            return &op;
        }
    }
    return nullptr;
}

const char* Text(const reflect::Record& r, const char* key)
{
    const reflect::MetaValue* v = reflect::FindEntry(r, key);
    return v && v->m_Kind != reflect::ValueKind::LIST && v->m_Kind != reflect::ValueKind::OBJECT ? v->m_Text : "";
}

bool AddKind(Catalogue& c, const reflect::Record& r, std::string* errors)
{
    const u32 inputBegin = static_cast<u32>(c.m_Sockets.m_Name.size());
    if (!AddSockets(c, r, reflect::FindEntry(r, "inputs"), true, errors))
    {
        return false;
    }
    const u32 outputBegin = static_cast<u32>(c.m_Sockets.m_Name.size());
    if (!AddSockets(c, r, reflect::FindEntry(r, "outputs"), false, errors))
    {
        return false;
    }
    const u32 outputEnd = static_cast<u32>(c.m_Sockets.m_Name.size());
    const u32 inputCount = outputBegin - inputBegin;
    const u32 outputCount = outputEnd - outputBegin;

    // One op for the node, or one per output (`ops: [...]`).
    std::vector<const OpName*> ops;
    if (const reflect::MetaValue* list = reflect::FindEntry(r, "ops"))
    {
        for (u32 i = 0; i < list->m_ItemCount; ++i)
        {
            ops.push_back(FindOp(list->m_Items[i].m_Text));
            if (!ops.back())
            {
                Fail(errors, r, std::string("unknown op '") + list->m_Items[i].m_Text + "'");
                return false;
            }
        }
        if (ops.size() != outputCount)
        {
            Fail(errors, r, "`ops` needs one op per output");
            return false;
        }
    }
    else
    {
        const OpName* op = FindOp(Text(r, "op"));
        if (!op)
        {
            Fail(errors, r, std::string("unknown or missing op '") + Text(r, "op") + "'");
            return false;
        }
        ops.assign(outputCount > 0 ? outputCount : 1, op);
    }

    u32 imm = 0;
    const Op kindOp = ops[0]->m_Op;
    if (kindOp == Op::ATTR)
    {
        Attribute a = Attribute::UV;
        if (!ParseAttribute(Text(r, "attr"), a))
        {
            Fail
            (
                errors,
                r,
                std::string("op attr needs `attr: uv|normal|position|view`, found '") + Text(r, "attr") + "'"
            );
            return false;
        }
        imm = static_cast<u32>(a);
    }
    else if (kindOp == Op::CALL)
    {
        u32 found = NO_KIND;
        for (u32 i = 0; i < static_cast<u32>(Builtin::STRING_COUNT); ++i)
        {
            if (std::strcmp(Text(r, "cpu"), kBuiltins[i]) == 0)
            {
                found = i;
            }
        }
        if (found == NO_KIND || Text(r, "hlsl")[0] == '\0')
        {
            Fail
            (
                errors,
                r,
                std::string("op call needs `cpu:` naming a builtin (checker, fresnel_schlick) and `hlsl:`; found cpu '"
                ) + Text(r, "cpu") +
                    "'"
            );
            return false;
        }
        imm = found;
    }
    // Shape checks per op: the lowering relies on them.
    const SocketType* types = c.m_Sockets.m_Type.data();
    bool shapeOk = true;
    switch (kindOp)
    {
        case Op::OUTPUT:
            shapeOk = inputCount == 1 && outputCount == 0 && types[inputBegin] == SocketType::SURFACE;
            break;
        case Op::SURFACE:
            shapeOk =
                inputCount == SURFACE_FIELD_COUNT && outputCount == 1 && types[outputBegin] == SocketType::SURFACE;
            break;
        case Op::ATTR:
            shapeOk = inputCount == 0 && outputCount == 1;
            break;
        case Op::STRING_COUNT: // pass
            shapeOk = inputCount == 1 && outputCount == 1;
            break;
        case Op::MIX:
            shapeOk = inputCount == 3 && outputCount == 1 && types[inputBegin] == SocketType::FLOAT;
            break;
        case Op::COMBINE3:
            shapeOk = inputCount == 3 && outputCount == 1;
            break;
        case Op::SATURATE:
        case Op::NORMALIZE:
            shapeOk = inputCount == 1 && outputCount == 1;
            break;
        case Op::EXTRACT:
            shapeOk = inputCount == 1;
            break;
        case Op::CALL:
            shapeOk = outputCount == 1;
            break;
        case Op::TEXTURE: // (uv, scale, slot) -> colour; Lower reads the slot as an immediate
            shapeOk = inputCount == 3 && outputCount == 1 && types[inputBegin] == SocketType::VEC2 &&
                      types[inputBegin + 1] == SocketType::FLOAT && types[inputBegin + 2] == SocketType::FLOAT &&
                      types[outputBegin] == SocketType::COLOR;
            break;
        default:
            shapeOk = inputCount == 2 && outputCount == 1;
            break;
    }
    if (!shapeOk)
    {
        Fail(errors, r, std::string("socket count or types do not fit op '") + ops[0]->m_Name + "'");
        return false;
    }
    for (u32 i = 0; i < outputCount; ++i)
    {
        c.m_Sockets.m_Op[outputBegin + i] = ops[i]->m_Op;
        c.m_Sockets.m_Imm[outputBegin + i] = ops[i]->m_Op == Op::EXTRACT ? ops[i]->m_Imm : imm;
    }
    c.m_Name.emplace_back(r.m_Name);
    c.m_Category.emplace_back(Text(r, "category"));
    c.m_Doc.emplace_back(Text(r, "doc"));
    c.m_InputBegin.push_back(inputBegin);
    c.m_InputCount.push_back(inputCount);
    c.m_OutputBegin.push_back(outputBegin);
    c.m_OutputCount.push_back(outputCount);
    c.m_KindOp.push_back(kindOp);
    return true;
}
} // namespace

#ifdef PRISMLAB_MATERIAL_NO_CATALOGUE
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

bool BuildCatalogue(const reflect::Registry& registry, Catalogue& out, std::string* errors)
{
    out = Catalogue{};
    bool ok = true;
    for (const reflect::Record* r : reflect::FindRecords(registry, "node"))
    {
        if (FindKind(out, r->m_Name) != NO_KIND)
        {
            Fail(errors, *r, "defined twice");
            ok = false;
            continue;
        }
        const size_t socketsBefore = out.m_Sockets.m_Name.size();
        if (!AddKind(out, *r, errors))
        {
            ok = false;
            // Drop the half-added sockets so the tables stay consistent.
            SocketTable& s = out.m_Sockets;
            s.m_Name.resize(socketsBefore);
            s.m_Type.resize(socketsBefore);
            s.m_DefaultKind.resize(socketsBefore);
            s.m_Default.resize(socketsBefore);
            s.m_Attribute.resize(socketsBefore);
            s.m_Op.resize(socketsBefore);
            s.m_Imm.resize(socketsBefore);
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

u32 FindKind(const Catalogue& catalogue, std::string_view name)
{
    for (u32 i = 0; i < catalogue.Count(); ++i)
    {
        if (catalogue.m_Name[i] == name)
        {
            return i;
        }
    }
    return NO_KIND;
}

ValueType IrType(SocketType type)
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
    return type < SocketType::STRING_COUNT ? kSocketTypes[static_cast<u32>(type)] : "?";
}

graph::Error AddMaterialNode(graph::Graph& graph, const Catalogue& catalogue, u32 kind, graph::NodeHandle* outNode)
{
    if (kind >= catalogue.Count())
    {
        return graph::Error::INVALID_ARGUMENT;
    }
    std::vector<graph::SocketTypeId> inputs;
    std::vector<graph::SocketTypeId> outputs;
    for (u32 i = 0; i < catalogue.m_InputCount[kind]; ++i)
    {
        inputs.push_back(static_cast<graph::SocketTypeId>(catalogue.m_Sockets.m_Type[catalogue.m_InputBegin[kind] + i]));
    }
    for (u32 i = 0; i < catalogue.m_OutputCount[kind]; ++i)
    {
        outputs.push_back(static_cast<graph::SocketTypeId>(catalogue.m_Sockets.m_Type[catalogue.m_OutputBegin[kind] + i]));
    }
    return graph::AddNode(graph, { .m_Kind = kind, .m_InputTypes = inputs, .m_OutputTypes = outputs }, outNode);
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
