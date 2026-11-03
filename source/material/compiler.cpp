// source/material/compiler.cpp
// Lowering (graph -> IR), IR validation, optimisation (constant folding + CSE in one forward pass, then DCE with
// compaction) and the CPU reference interpreter. EvaluateOp is the single definition of every op's arithmetic:
// folding uses it, the interpreter uses it, and hlsl.cpp mirrors it line by line (tests compare both).
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>

#include <material/compiler.h>

namespace material
{
namespace
{
constexpr f32 CHECKER_DARK = 0.2f;
constexpr f32 CHECKER_LIGHT = 0.8f;
constexpr f32 FRESNEL_EXPONENT = 5.0f;
// Inputs of an op-texture kind (catalogue.cpp checks the shape): uv, scale (multiplies uv), slot (compile-time).
constexpr u32 TEXTURE_UV_INPUT = 0;
constexpr u32 TEXTURE_SCALE_INPUT = 1;
constexpr u32 TEXTURE_SLOT_INPUT = 2;
constexpr f32 TEXEL_CENTRE = 0.5f;
constexpr f32 BYTE_MAX = 255.0f;

void Report(std::vector<Diagnostic>& out, DiagCode code, graph::NodeHandle node, u32 slot, std::string message)
{
    Diagnostic d;
    d.m_Code = code;
    d.m_Node = node;
    d.m_Slot = slot;
    d.m_Message = std::move(message);
    out.push_back(std::move(d));
}

f32 Component(const Vec4& v, u32 i)
{
    return i == 0 ? v.m_X : i == 1 ? v.m_Y : i == 2 ? v.m_Z : v.m_W;
}

void SetComponent(Vec4& v, u32 i, f32 value)
{
    (i == 0 ? v.m_X : i == 1 ? v.m_Y : i == 2 ? v.m_Z : v.m_W) = value;
}

// Zeroes the components a type does not have, so DOT and NORMALIZE can work on all four.
Vec4 Mask(Vec4 v, ValueType type)
{
    const u32 n = ComponentCount(type);
    for (u32 i = n; i < 4; ++i)
    {
        SetComponent(v, i, 0.0f);
    }
    return v;
}

template <typename F>
Vec4 PerComponent(const Vec4& a, const Vec4& b, F f)
{
    return { f(a.m_X, b.m_X), f(a.m_Y, b.m_Y), f(a.m_Z, b.m_Z), f(a.m_W, b.m_W) };
}

f32 Dot4(const Vec4& a, const Vec4& b)
{
    return a.m_X * b.m_X + a.m_Y * b.m_Y + a.m_Z * b.m_Z + a.m_W * b.m_W;
}

f32 Saturate(f32 x)
{
    return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
}

struct LinkIndex
{
    std::vector<graph::SocketHandle> m_From; // by input socket slot: the output feeding it, or a null handle
};

LinkIndex BuildLinkIndex(const graph::Graph& g)
{
    LinkIndex index;
    std::vector<graph::LinkHandle> links;
    graph::ListLinks(g, links);
    for (graph::LinkHandle l : links)
    {
        graph::LinkRecord r;
        graph::GetLink(g, l, &r);
        if (index.m_From.size() <= r.m_ToSocket.m_Index)
        {
            index.m_From.resize(r.m_ToSocket.m_Index + 1);
        }
        index.m_From[r.m_ToSocket.m_Index] = r.m_FromSocket;
    }
    return index;
}
} // namespace

const char* DiagName(DiagCode code)
{
    static const char* const NAMES[] = { "UNKNOWN_KIND",      "SOCKET_MISMATCH", "NO_OUTPUT", "MULTIPLE_OUTPUTS",
                                         "UNLINKED_REQUIRED", "TYPE_MISMATCH",   "CYCLE",     "INVALID_IR",
                                         "NOT_CONSTANT" };
    return NAMES[static_cast<u32>(code)];
}

void SetDefault(SocketDefaults& defaults, graph::SocketHandle socket, Vec4 value)
{
    if (defaults.m_Value.size() <= socket.m_Index)
    {
        defaults.m_Value.resize(socket.m_Index + 1);
        defaults.m_Set.resize(socket.m_Index + 1, 0);
    }
    defaults.m_Value[socket.m_Index] = value;
    defaults.m_Set[socket.m_Index] = 1;
}

bool Lower(
    graph::Graph& g,
    const Catalogue& cat,
    const SocketDefaults& defaults,
    const LowerOptions& options,
    Ir& ir,
    std::vector<Diagnostic>& diags
)
{
    ir = Ir{};
    const size_t errorsBefore = diags.size();
    std::span<const graph::NodeHandle> order;
    if (graph::TopologicalOrder(g, &order) != graph::Error::NONE)
    {
        Report(diags, DiagCode::CYCLE, {}, 0, "the graph has a cycle");
        return false;
    }
    const LinkIndex links = BuildLinkIndex(g);
    std::vector<u32> valueOfOutput; // by output socket slot
    std::vector<SocketType> typeOfOutput;
    u32 outputs = 0;

    for (graph::NodeHandle node : order)
    {
        graph::NodeRecord n;
        graph::GetNode(g, node, &n);
        if (n.m_Kind >= cat.Count())
        {
            Report
            (
                diags,
                DiagCode::UNKNOWN_KIND,
                node,
                0,
                "node kind " + std::to_string(n.m_Kind) + " is not in the catalogue"
            );
            continue;
        }
        const u32 kind = n.m_Kind;
        const std::string& name = cat.m_Name[kind];
        const u32 inBegin = cat.m_InputBegin[kind];
        const u32 inCount = cat.m_InputCount[kind];
        const u32 outBegin = cat.m_OutputBegin[kind];
        const u32 outCount = cat.m_OutputCount[kind];

        // Sockets must match the kind: count and types, slot by slot.
        bool shapeOk = !graph::IsValid(g, graph::FindSocket(g, node, graph::Direction::INPUT, inCount)) &&
                       !graph::IsValid(g, graph::FindSocket(g, node, graph::Direction::OUTPUT, outCount));
        std::vector<graph::SocketHandle> inSockets(inCount);
        std::vector<graph::SocketHandle> outSockets(outCount);
        for (u32 s = 0; s < inCount && shapeOk; ++s)
        {
            inSockets[s] = graph::FindSocket(g, node, graph::Direction::INPUT, s);
            graph::SocketRecord r;
            shapeOk = graph::GetSocket(g, inSockets[s], &r) == graph::Error::NONE &&
                      r.m_Type == static_cast<graph::SocketTypeId>(cat.m_Sockets.m_Type[inBegin + s]);
        }
        for (u32 s = 0; s < outCount && shapeOk; ++s)
        {
            outSockets[s] = graph::FindSocket(g, node, graph::Direction::OUTPUT, s);
            graph::SocketRecord r;
            shapeOk = graph::GetSocket(g, outSockets[s], &r) == graph::Error::NONE &&
                      r.m_Type == static_cast<graph::SocketTypeId>(cat.m_Sockets.m_Type[outBegin + s]);
        }
        if (!shapeOk)
        {
            Report(diags, DiagCode::SOCKET_MISMATCH, node, 0, "the sockets of this node do not match its kind " + name);
            continue;
        }

        // Inputs: linked values (converted), or defaults as parameters / constants / attributes.
        std::vector<u32> args(inCount, NO_VALUE);
        bool inputsOk = true;
        u32 textureSlot = 0;
        for (u32 s = 0; s < inCount; ++s)
        {
            const u32 row = inBegin + s;
            const SocketType want = cat.m_Sockets.m_Type[row];
            const SourceRef source{ node, 0, static_cast<u8>(s) };
            const graph::SocketHandle from =
                inSockets[s].m_Index < links.m_From.size() ? links.m_From[inSockets[s].m_Index] : graph::SocketHandle{};
            if (cat.m_KindOp[kind] == Op::TEXTURE && s == TEXTURE_SLOT_INPUT)
            {
                // The slot picks a binding, so it is part of the shader text: a typed value, never a parameter or a link.
                if (graph::IsValid(g, from))
                {
                    Report
                    (
                        diags,
                        DiagCode::NOT_CONSTANT,
                        node,
                        s,
                        std::string("input '") + cat.m_Sockets.m_Name[row] + "' of " + name +
                            " is read when compiling; type a number instead of linking it"
                    );
                    inputsOk = false;
                    continue;
                }
                const bool set = inSockets[s].m_Index < defaults.m_Set.size() && defaults.m_Set[inSockets[s].m_Index];
                const f32 value =
                    std::round(set ? defaults.m_Value[inSockets[s].m_Index].m_X : cat.m_Sockets.m_Default[row].m_X);
                textureSlot = value <= 0.0f                ? 0u
                              : value >= TEXTURE_SLOTS - 1 ? TEXTURE_SLOTS - 1
                                                           : static_cast<u32>(value);
                continue;
            }
            if (graph::IsValid(g, from))
            {
                const u32 v = from.m_Index < valueOfOutput.size() ? valueOfOutput[from.m_Index] : NO_VALUE;
                if (v == NO_VALUE)
                {
                    inputsOk = false;  // the source node failed; it has its own diagnostic
                    continue;
                }
                const ValueType have = IrType(typeOfOutput[from.m_Index]);
                const ValueType need = IrType(want);
                if (have == need)
                {
                    args[s] = v;
                }
                else if (have == ValueType::F1 && ComponentCount(need) > 1)
                {
                    args[s] = Emit(ir, Op::SPLAT, need, { v }, 0, source);
                }
                else
                {
                    Report
                    (
                        diags,
                        DiagCode::TYPE_MISMATCH,
                        node,
                        s,
                        std::string("input '") + cat.m_Sockets.m_Name[row] + "' of " + name + " cannot take a " +
                            SocketTypeName(typeOfOutput[from.m_Index])
                    );
                    inputsOk = false;
                }
                continue;
            }
            switch (cat.m_Sockets.m_DefaultKind[row])
            {
                case DefaultKind::NONE:
                    Report
                    (
                        diags,
                        DiagCode::UNLINKED_REQUIRED,
                        node,
                        s,
                        std::string("input '") + cat.m_Sockets.m_Name[row] + "' of " + name + " must be connected"
                    );
                    inputsOk = false;
                    break;
                case DefaultKind::ATTRIBUTE:
                    args[s] =
                        Emit(ir, Op::ATTR, IrType(want), {}, static_cast<u32>(cat.m_Sockets.m_Attribute[row]), source);
                    break;
                case DefaultKind::VALUE:
                {
                    const bool set = inSockets[s].m_Index < defaults.m_Set.size() && defaults.m_Set[inSockets[s].m_Index];
                    const Vec4 value =
                        Mask(set ? defaults.m_Value[inSockets[s].m_Index] : cat.m_Sockets.m_Default[row], IrType(want));
                    if (options.m_BakeDefaults)
                    {
                        ir.m_Consts.push_back(value);
                        args[s] =
                            Emit(ir, Op::CONST, IrType(want), {}, static_cast<u32>(ir.m_Consts.size() - 1), source);
                    }
                    else
                    {
                        ir.m_Params.push_back(value);
                        ir.m_ParamSource.push_back(source);
                        args[s] =
                            Emit(ir, Op::PARAM, IrType(want), {}, static_cast<u32>(ir.m_Params.size() - 1), source);
                    }
                    break;
                }
            }
        }
        if (!inputsOk)
        {
            continue;
        }

        if (cat.m_KindOp[kind] == Op::OUTPUT)
        {
            if (outputs++ == 0)
            {
                Emit(ir, Op::OUTPUT, ValueType::NONE, { args[0] }, 0, { node, 0, 0 });
            }
            else
            {
                Report(diags, DiagCode::MULTIPLE_OUTPUTS, node, 0, "more than one MaterialOutput node");
            }
            continue;
        }
        for (u32 s = 0; s < outCount; ++s)
        {
            const u32 row = outBegin + s;
            const Op op = cat.m_Sockets.m_Op[row];
            const ValueType type = IrType(cat.m_Sockets.m_Type[row]);
            const SourceRef source{ node, 1, static_cast<u8>(s) };
            u32 v = NO_VALUE;
            if (op == Op::STRING_COUNT)  // pass
            {
                v = args[0];
            }
            else if (op == Op::TEXTURE)
            {
                const u32 scale = Emit(ir, Op::SPLAT, ValueType::F2, { args[TEXTURE_SCALE_INPUT] }, 0, source);
                const u32 uv = Emit(ir, Op::MUL, ValueType::F2, { args[TEXTURE_UV_INPUT], scale }, 0, source);
                v = Emit(ir, Op::TEXTURE, type, { uv }, textureSlot, source);
            }
            else if (op == Op::ATTR || op == Op::EXTRACT)
            {
                v = op == Op::ATTR ? Emit(ir, Op::ATTR, type, {}, cat.m_Sockets.m_Imm[row], source)
                                   : Emit(ir, Op::EXTRACT, type, { args[0] }, cat.m_Sockets.m_Imm[row], source);
            }
            else
            {
                v = EmitArgs(ir, op, type, args.data(), inCount, cat.m_Sockets.m_Imm[row], source);
            }
            if (valueOfOutput.size() <= outSockets[s].m_Index)
            {
                valueOfOutput.resize(outSockets[s].m_Index + 1, NO_VALUE);
                typeOfOutput.resize(outSockets[s].m_Index + 1, SocketType::FLOAT);
            }
            valueOfOutput[outSockets[s].m_Index] = v;
            typeOfOutput[outSockets[s].m_Index] = cat.m_Sockets.m_Type[row];
        }
    }
    if (outputs == 0)
    {
        Report(diags, DiagCode::NO_OUTPUT, {}, 0, "the material has no MaterialOutput node");
    }
    if (diags.size() == errorsBefore)
    {
        std::string error;
        if (!ValidateIr(ir, &error))
        {
            Report(diags, DiagCode::INVALID_IR, {}, 0, error);
        }
    }
    return diags.size() == errorsBefore;
}

bool ValidateIr(const Ir& ir, std::string* error)
{
    auto fail = [&](u32 i, const char* what)
    {
        if (error)
        {
            *error = "instruction %" + std::to_string(i) + " (" + OpName(ir.m_Op[i]) + "): " + what;
        }
        return false;
    };
    u32 outputs = 0;
    for (u32 i = 0; i < ir.Count(); ++i)
    {
        const Op op = ir.m_Op[i];
        const ValueType type = ir.m_Type[i];
        for (u32 a = 0; a < ir.m_ArgCount[i]; ++a)
        {
            if (Arg(ir, i, a) >= i)
            {
                return fail(i, "argument not defined before use");
            }
        }
        auto argType = [&](u32 a)
        {
            return ir.m_Type[Arg(ir, i, a)];
        };
        auto count = [&](u32 n)
        {
            return ir.m_ArgCount[i] == n;
        };
        switch (op)
        {
            case Op::CONST:
                if (ir.m_Imm[i] >= ir.m_Consts.size())
                {
                    return fail(i, "constant index out of range");
                }
                break;
            case Op::PARAM:
                if (ir.m_Imm[i] >= ir.m_Params.size())
                {
                    return fail(i, "parameter slot out of range");
                }
                break;
            case Op::ADD:
            case Op::SUB:
            case Op::MUL:
            case Op::DIV:
            case Op::POW:
                if (!count(2) || argType(0) != type || argType(1) != type)
                {
                    return fail(i, "needs two arguments of the result type");
                }
                break;
            case Op::MIX:
                if (!count(3) || argType(0) != ValueType::F1 || argType(1) != type || argType(2) != type)
                {
                    return fail(i, "needs (f1 factor, a, b) of the result type");
                }
                break;
            case Op::DOT:
                if (!count(2) || type != ValueType::F1 || argType(0) != argType(1))
                {
                    return fail(i, "needs two equal vector arguments and an f1 result");
                }
                break;
            case Op::SPLAT:
                if (!count(1) || argType(0) != ValueType::F1)
                {
                    return fail(i, "needs one f1 argument");
                }
                break;
            case Op::SURFACE:
                if (!count(SURFACE_FIELD_COUNT) || type != ValueType::SURFACE)
                {
                    return fail(i, "needs the surface fields");
                }
                break;
            case Op::TEXTURE:
                if (!count(1) || argType(0) != ValueType::F2 || ir.m_Imm[i] >= TEXTURE_SLOTS ||
                    (type != ValueType::F3 && type != ValueType::F4))
                {
                    return fail(i, "needs one f2 uv, a slot below TEXTURE_SLOTS and an f3 / f4 result");
                }
                break;
            case Op::OUTPUT:
                if (!count(1) || argType(0) != ValueType::SURFACE)
                {
                    return fail(i, "needs one surface argument");
                }
                ++outputs;
                break;
            default:
                break;
        }
    }
    if (outputs != 1)
    {
        if (error)
        {
            *error = "the IR needs exactly one output, has " + std::to_string(outputs);
        }
        return false;
    }
    return true;
}

OptimizeStats Optimize(Ir& ir)
{
    OptimizeStats stats;
    const u32 count = ir.Count();
    std::vector<u32> remap(count);
    std::unordered_map<std::string, u32> seen;
    std::string key;
    for (u32 i = 0; i < count; ++i)
    {
        remap[i] = i;
        for (u32 a = 0; a < ir.m_ArgCount[i]; ++a)
        {
            u32& arg = ir.m_Args[ir.m_ArgBegin[i] + a];
            arg = remap[arg];
        }
        const Op op = ir.m_Op[i];
        // Fold: every argument is a constant and the op is pure arithmetic.
        const bool foldable = op != Op::CONST && op != Op::PARAM && op != Op::ATTR && op != Op::SURFACE &&
                              op != Op::OUTPUT && op != Op::TEXTURE && ir.m_ArgCount[i] > 0;
        bool allConst = foldable;
        for (u32 a = 0; a < ir.m_ArgCount[i] && allConst; ++a)
        {
            allConst = ir.m_Op[Arg(ir, i, a)] == Op::CONST;
        }
        if (allConst)
        {
            Vec4 args[SURFACE_FIELD_COUNT];
            for (u32 a = 0; a < ir.m_ArgCount[i]; ++a)
            {
                args[a] = ir.m_Consts[ir.m_Imm[Arg(ir, i, a)]];
            }
            ir.m_Consts.push_back(EvaluateOp(op, ir.m_Type[i], ir.m_Imm[i], args, ir.m_ArgCount[i]));
            ir.m_Op[i] = Op::CONST;
            ir.m_Imm[i] = static_cast<u32>(ir.m_Consts.size() - 1);
            ir.m_ArgCount[i] = 0;
            ++stats.m_Folded;
        }
        // CSE: same op, type, immediate (constant value for CONST) and arguments.
        if (ir.m_Op[i] == Op::OUTPUT || ir.m_Op[i] == Op::PARAM)
        {
            continue;  // parameters are separate edit slots even with equal values
        }
        key.assign(reinterpret_cast<const char*>(&ir.m_Op[i]), 1);
        key.append(reinterpret_cast<const char*>(&ir.m_Type[i]), 1);
        if (ir.m_Op[i] == Op::CONST)
        {
            key.append(reinterpret_cast<const char*>(&ir.m_Consts[ir.m_Imm[i]]), sizeof(Vec4));
        }
        else
        {
            key.append(reinterpret_cast<const char*>(&ir.m_Imm[i]), sizeof(u32));
        }
        for (u32 a = 0; a < ir.m_ArgCount[i]; ++a)
        {
            const u32 arg = Arg(ir, i, a);
            key.append(reinterpret_cast<const char*>(&arg), sizeof(u32));
        }
        auto [it, inserted] = seen.emplace(key, i);
        if (!inserted)
        {
            remap[i] = it->second;
            ++stats.m_Merged;
        }
    }

    // DCE: live = reachable from OUTPUT; then compact values, constants and parameter slots.
    std::vector<u8> live(count, 0);
    for (u32 i = count; i-- > 0;)
    {
        if (ir.m_Op[i] == Op::OUTPUT)
        {
            live[i] = 1;
        }
        if (live[i])
        {
            for (u32 a = 0; a < ir.m_ArgCount[i]; ++a)
            {
                live[Arg(ir, i, a)] = 1;
            }
        }
    }
    Ir out;
    out.m_Op.reserve(count);
    std::vector<u32> newId(count, NO_VALUE);
    std::vector<u32> newParam(ir.m_Params.size(), NO_VALUE);
    for (u32 i = 0; i < count; ++i)
    {
        if (!live[i])
        {
            ++stats.m_Removed;
            continue;
        }
        u32 imm = ir.m_Imm[i];
        if (ir.m_Op[i] == Op::CONST)
        {
            out.m_Consts.push_back(ir.m_Consts[imm]);
            imm = static_cast<u32>(out.m_Consts.size() - 1);
        }
        else if (ir.m_Op[i] == Op::PARAM)
        {
            if (newParam[imm] == NO_VALUE)
            {
                newParam[imm] = static_cast<u32>(out.m_Params.size());
                out.m_Params.push_back(ir.m_Params[imm]);
                out.m_ParamSource.push_back(ir.m_ParamSource[imm]);
            }
            imm = newParam[imm];
        }
        u32 args[SURFACE_FIELD_COUNT];
        for (u32 a = 0; a < ir.m_ArgCount[i]; ++a)
        {
            args[a] = newId[Arg(ir, i, a)];
        }
        newId[i] = EmitArgs(out, ir.m_Op[i], ir.m_Type[i], args, ir.m_ArgCount[i], imm, ir.m_Source[i]);
    }
    stats.m_ParamsRemoved = static_cast<u32>(ir.m_Params.size() - out.m_Params.size());
    ir = std::move(out);
    return stats;
}

Vec4 EvaluateOp(Op op, ValueType type, u32 imm, const Vec4* a, u32 /*argCount: each op knows its arity*/)
{
    Vec4 r;
    switch (op)
    {
        case Op::SPLAT:
            r = { a[0].m_X, a[0].m_X, a[0].m_X, a[0].m_X };
            break;
        case Op::ADD:
            r = PerComponent
            (
                a[0],
                a[1],
                [](f32 x, f32 y)
                {
                    return x + y;
                }
            );
            break;
        case Op::SUB:
            r = PerComponent
            (
                a[0],
                a[1],
                [](f32 x, f32 y)
                {
                    return x - y;
                }
            );
            break;
        case Op::MUL:
            r = PerComponent
            (
                a[0],
                a[1],
                [](f32 x, f32 y)
                {
                    return x * y;
                }
            );
            break;
        case Op::DIV:
            r = PerComponent
            (
                a[0],
                a[1],
                [](f32 x, f32 y)
                {
                    return y != 0.0f ? x / y : 0.0f;
                }
            );
            break;
        case Op::POW:
            r = PerComponent
            (
                a[0],
                a[1],
                [](f32 x, f32 y)
                {
                    return std::pow(x > 0.0f ? x : 0.0f, y);
                }
            );
            break;
        case Op::SATURATE:
            r = { Saturate(a[0].m_X), Saturate(a[0].m_Y), Saturate(a[0].m_Z), Saturate(a[0].m_W) };
            break;
        case Op::MIX:
        {
            const f32 t = a[0].m_X;
            r = PerComponent
            (
                a[1],
                a[2],
                [t](f32 x, f32 y)
                {
                    return x + (y - x) * t;
                }
            );
            break;
        }
        case Op::DOT:
            r = { Dot4(a[0], a[1]), 0.0f, 0.0f, 0.0f };
            break;
        case Op::NORMALIZE:
        {
            const f32 length = std::sqrt(Dot4(a[0], a[0]));
            r = length > 0.0f ? Vec4{ a[0].m_X / length, a[0].m_Y / length, a[0].m_Z / length, a[0].m_W / length }
                              : Vec4{};
            break;
        }
        case Op::COMBINE3:
            r = { a[0].m_X, a[1].m_X, a[2].m_X, 0.0f };
            break;
        case Op::EXTRACT:
            r = { Component(a[0], imm), 0.0f, 0.0f, 0.0f };
            break;
        case Op::CALL:
            if (imm == static_cast<u32>(Builtin::CHECKER))
            {
                const f32 s = a[1].m_X;
                const f32 sum = std::floor(a[0].m_X * s) + std::floor(a[0].m_Y * s);
                const f32 c = (sum - 2.0f * std::floor(sum * 0.5f)) > 0.5f ? CHECKER_LIGHT : CHECKER_DARK;
                r = { c, c, c, 0.0f };
            }
            else
            {
                const f32 ior = a[0].m_X;
                const f32 f = (ior - 1.0f) / (ior + 1.0f);
                const f32 f0 = f * f;
                const f32 cosTheta = Saturate(Dot4(a[1], a[2]));
                r = { f0 + (1.0f - f0) * std::pow(1.0f - cosTheta, FRESNEL_EXPONENT), 0.0f, 0.0f, 0.0f };
            }
            break;
        default:
            break;
    }
    return Mask(r, type);
}

Vec4 SampleTexture(const Texture& texture, f32 u, f32 v)
{
    if (!texture.m_Rgba8 || texture.m_Width == 0 || texture.m_Height == 0)
    {
        return { 1.0f, 1.0f, 1.0f, 1.0f };
    }
    const i64 w = texture.m_Width;
    const i64 h = texture.m_Height;
    const f32 tu = u * static_cast<f32>(w) - TEXEL_CENTRE;
    const f32 tv = v * static_cast<f32>(h) - TEXEL_CENTRE;
    const f32 fu = std::floor(tu);
    const f32 fv = std::floor(tv);
    const f32 au = tu - fu;
    const f32 av = tv - fv;
    auto wrap = [](i64 i, i64 n)
    {
        const i64 m = i % n;
        return m < 0 ? m + n : m;
    };
    const i64 x0 = wrap(static_cast<i64>(fu), w);
    const i64 x1 = wrap(static_cast<i64>(fu) + 1, w);
    const i64 y0 = wrap(static_cast<i64>(fv), h);
    const i64 y1 = wrap(static_cast<i64>(fv) + 1, h);
    auto texel = [&](i64 x, i64 y, u32 c)
    {
        return static_cast<f32>(texture.m_Rgba8[(y * w + x) * 4 + c]) / BYTE_MAX;
    };
    f32 out[4];
    for (u32 c = 0; c < 4; ++c)
    {
        const f32 top = texel(x0, y0, c) + (texel(x1, y0, c) - texel(x0, y0, c)) * au;
        const f32 bottom = texel(x0, y1, c) + (texel(x1, y1, c) - texel(x0, y1, c)) * au;
        out[c] = top + (bottom - top) * av;
    }
    return { out[0], out[1], out[2], out[3] };
}

void Interpret(
    const Ir& ir,
    const ShadingInputs& inputs,
    const std::vector<Vec4>& params,
    std::vector<Vec4>& values,
    MaterialSurface* surface
)
{
    const std::vector<Vec4>& p = params.empty() ? ir.m_Params : params;
    values.assign(ir.Count(), Vec4{});
    Vec4 args[SURFACE_FIELD_COUNT];
    for (u32 i = 0; i < ir.Count(); ++i)
    {
        const Op op = ir.m_Op[i];
        const ValueType type = ir.m_Type[i];
        switch (op)
        {
            case Op::CONST:
                values[i] = ir.m_Consts[ir.m_Imm[i]];
                break;
            case Op::PARAM:
                values[i] = Mask(ir.m_Imm[i] < p.size() ? p[ir.m_Imm[i]] : Vec4{}, type);
                break;
            case Op::ATTR:
            {
                const Attribute attribute = static_cast<Attribute>(ir.m_Imm[i]);
                const Vec4& v = attribute == Attribute::UV         ? inputs.m_Uv
                                : attribute == Attribute::NORMAL   ? inputs.m_Normal
                                : attribute == Attribute::POSITION ? inputs.m_Position
                                                                   : inputs.m_View;
                values[i] = Mask(v, type);
                break;
            }
            case Op::TEXTURE:
            {
                const Vec4& uv = values[Arg(ir, i, 0)];
                const Texture white{};
                const Texture& t = inputs.m_Textures ? inputs.m_Textures[ir.m_Imm[i]] : white;
                values[i] = Mask(SampleTexture(t, uv.m_X, uv.m_Y), type);
                break;
            }
            case Op::SURFACE:
            case Op::OUTPUT:
                break;  // records, not values
            default:
                for (u32 a = 0; a < ir.m_ArgCount[i]; ++a)
                {
                    args[a] = values[Arg(ir, i, a)];
                }
                values[i] = EvaluateOp(op, type, ir.m_Imm[i], args, ir.m_ArgCount[i]);
                break;
        }
        if (op == Op::OUTPUT && surface)
        {
            const u32 s = Arg(ir, i, 0);
            auto field = [&](SurfaceField f)
            {
                return values[Arg(ir, s, static_cast<u32>(f))];
            };
            surface->m_BaseColor = field(SurfaceField::BASE_COLOR);
            surface->m_BaseMetalness = field(SurfaceField::BASE_METALNESS).m_X;
            surface->m_SpecularRoughness = field(SurfaceField::SPECULAR_ROUGHNESS).m_X;
            surface->m_SpecularIor = field(SurfaceField::SPECULAR_IOR).m_X;
            surface->m_EmissionColor = field(SurfaceField::EMISSION_COLOR);
            surface->m_GeometryNormal = field(SurfaceField::GEOMETRY_NORMAL);
            surface->m_GeometryOpacity = field(SurfaceField::GEOMETRY_OPACITY).m_X;
        }
    }
}
}  // namespace material
