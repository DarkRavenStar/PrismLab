// source/material/Ir.cpp
// IR helpers: append, names, the text dump used by golden tests.
#include <cstdio>

#include <material/Ir.h>

namespace material
{
u32 Argument(const Ir& ir, u32 value, u32 index)
{
    return ir.m_Arguments[ir.m_ArgumentBegin[value] + index];
}

u32 ComponentCount(ValueType type)
{
    switch (type)
    {
        case ValueType::F1:
            return 1;
        case ValueType::F2:
            return 2;
        case ValueType::F3:
            return 3;
        case ValueType::F4:
            return 4;
        default:
            return 0;
    }
}

const char* OpKeyword(Op op)
{
    static const char* const NAMES[] = { "const",   "param", "attr",     "splat",  "add",    "sub",       "mul",
                                         "div",     "pow",   "saturate", "mix",    "dot",    "normalize", "combine3",
                                         "extract", "call",  "surface",  "output", "texture" };
    static_assert(sizeof(NAMES) / sizeof(NAMES[0]) == static_cast<size_t>(Op::STRING_COUNT));
    return op < Op::STRING_COUNT ? NAMES[static_cast<u32>(op)] : "?";
}

const char* ValueTypeName(ValueType type)
{
    static const char* const NAMES[] = { "f1", "f2", "f3", "f4", "surface", "none" };
    return NAMES[static_cast<u32>(type)];
}

u32 EmitArgs(Ir& ir, Op op, ValueType type, const u32* args, u32 argCount, u32 immediate, SourceRef source)
{
    const u32 id = ir.Count();
    ir.m_Op.push_back(op);
    ir.m_Type.push_back(type);
    ir.m_ArgumentBegin.push_back(static_cast<u32>(ir.m_Arguments.size()));
    ir.m_ArgumentCount.push_back(static_cast<u8>(argCount));
    ir.m_Immediate.push_back(immediate);
    ir.m_Source.push_back(source);
    ir.m_Arguments.insert(ir.m_Arguments.end(), args, args + argCount);
    return id;
}

u32 AppendInstruction(Ir& ir, Op op, ValueType type, std::initializer_list<u32> args, u32 immediate, SourceRef source)
{
    return EmitArgs(ir, op, type, args.begin(), static_cast<u32>(args.size()), immediate, source);
}

std::string DumpIr(const Ir& ir)
{
    std::string out;
    char line[160];
    for (u32 i = 0; i < ir.Count(); ++i)
    {
        std::snprintf(line, sizeof(line), "%%%u = %s %s", i, OpKeyword(ir.m_Op[i]), ValueTypeName(ir.m_Type[i]));
        out += line;
        for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
        {
            std::snprintf(line, sizeof(line), " %%%u", Argument(ir, i, a));
            out += line;
        }
        const Op op = ir.m_Op[i];
        if (op == Op::CONSTANT)
        {
            const Vec4& constant = ir.m_Constants[ir.m_Immediate[i]];
            std::snprintf
            (
                line,
                sizeof(line),
                " (%g, %g, %g, %g)",
                constant.m_X,
                constant.m_Y,
                constant.m_Z,
                constant.m_W
            );
            out += line;
        }
        else if (op == Op::PARAMETER || op == Op::ATTRIBUTE || op == Op::EXTRACT || op == Op::CALL || op == Op::TEXTURE)
        {
            std::snprintf(line, sizeof(line), " #%u", ir.m_Immediate[i]);
            out += line;
        }
        const SourceRef& source = ir.m_Source[i];
        std::snprintf
        (
            line,
            sizeof(line),
            "  ; node %u %s %u\n",
            source.m_Node.m_Index,
            source.m_IsOutput ? "out" : "in",
            source.m_Slot
        );
        out += line;
    }
    for (u32 p = 0; p < ir.m_Parameters.size(); ++p)
    {
        const Vec4& v = ir.m_Parameters[p];
        std::snprintf
        (
            line,
            sizeof(line),
            "param #%u = (%g, %g, %g, %g)  ; node %u in %u\n",
            p,
            v.m_X,
            v.m_Y,
            v.m_Z,
            v.m_W,
            ir.m_ParameterSource[p].m_Node.m_Index,
            ir.m_ParameterSource[p].m_Slot
        );
        out += line;
    }
    return out;
}
} // namespace material
