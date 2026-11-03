// source/material/ir.cpp
// IR helpers: append, names, the text dump used by golden tests.
#include <cstdio>

#include <material/ir.h>

namespace material
{
u32 Arg(const Ir& ir, u32 value, u32 index)
{
    return ir.m_Args[ir.m_ArgBegin[value] + index];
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

const char* OpName(Op op)
{
    static const char* const NAMES[] = { "const",   "param", "attr",     "splat",  "add",    "sub",       "mul",
                                         "div",     "pow",   "saturate", "mix",    "dot",    "normalize", "combine3",
                                         "extract", "call",  "surface",  "output", "texture" };
    static_assert(sizeof(NAMES) / sizeof(NAMES[0]) == static_cast<size_t>(Op::STRING_COUNT));
    return op < Op::STRING_COUNT ? NAMES[static_cast<u32>(op)] : "?";
}

const char* TypeName(ValueType type)
{
    static const char* const NAMES[] = { "f1", "f2", "f3", "f4", "surface", "none" };
    return NAMES[static_cast<u32>(type)];
}

u32 EmitArgs(Ir& ir, Op op, ValueType type, const u32* args, u32 argCount, u32 imm, SourceRef source)
{
    const u32 id = ir.Count();
    ir.m_Op.push_back(op);
    ir.m_Type.push_back(type);
    ir.m_ArgBegin.push_back(static_cast<u32>(ir.m_Args.size()));
    ir.m_ArgCount.push_back(static_cast<u8>(argCount));
    ir.m_Imm.push_back(imm);
    ir.m_Source.push_back(source);
    ir.m_Args.insert(ir.m_Args.end(), args, args + argCount);
    return id;
}

u32 Emit(Ir& ir, Op op, ValueType type, std::initializer_list<u32> args, u32 imm, SourceRef source)
{
    return EmitArgs(ir, op, type, args.begin(), static_cast<u32>(args.size()), imm, source);
}

std::string DumpIr(const Ir& ir)
{
    std::string out;
    char line[160];
    for (u32 i = 0; i < ir.Count(); ++i)
    {
        std::snprintf(line, sizeof(line), "%%%u = %s %s", i, OpName(ir.m_Op[i]), TypeName(ir.m_Type[i]));
        out += line;
        for (u32 a = 0; a < ir.m_ArgCount[i]; ++a)
        {
            std::snprintf(line, sizeof(line), " %%%u", Arg(ir, i, a));
            out += line;
        }
        const Op op = ir.m_Op[i];
        if (op == Op::CONST)
        {
            const Vec4& c = ir.m_Consts[ir.m_Imm[i]];
            std::snprintf(line, sizeof(line), " (%g, %g, %g, %g)", c.m_X, c.m_Y, c.m_Z, c.m_W);
            out += line;
        }
        else if (op == Op::PARAM || op == Op::ATTR || op == Op::EXTRACT || op == Op::CALL || op == Op::TEXTURE)
        {
            std::snprintf(line, sizeof(line), " #%u", ir.m_Imm[i]);
            out += line;
        }
        const SourceRef& s = ir.m_Source[i];
        std::snprintf(line, sizeof(line), "  ; node %u %s %u\n", s.m_Node.m_Index, s.m_Output ? "out" : "in", s.m_Slot);
        out += line;
    }
    for (u32 p = 0; p < ir.m_Params.size(); ++p)
    {
        const Vec4& v = ir.m_Params[p];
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
            ir.m_ParamSource[p].m_Node.m_Index,
            ir.m_ParamSource[p].m_Slot
        );
        out += line;
    }
    return out;
}
} // namespace material
