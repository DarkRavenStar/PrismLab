// source/material/Compiler.cpp
// Lowering (graph -> IR), IR validation, optimisation (constant folding + CSE in one forward pass, then DCE with
// compaction) and the CPU reference interpreter. EvaluateOp is the single definition of every op's arithmetic:
// folding uses it, the interpreter uses it, and HlslBackend.cpp mirrors it line by line (tests compare both).
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>

#include <material/Compiler.h>

#include <core/Array.h>
#include <core/StdAllocator.h>

namespace material
{
namespace
{
constexpr f32 CHECKER_DARK = 0.2f;
constexpr f32 CHECKER_LIGHT = 0.8f;
constexpr f32 FRESNEL_EXPONENT = 5.0f;
// Inputs of an op-texture kind (NodeCatalog.cpp checks the shape): uv, scale (multiplies uv), slot (compile-time).
constexpr u32 TEXTURE_UV_INPUT = 0;
constexpr u32 TEXTURE_SCALE_INPUT = 1;
constexpr u32 TEXTURE_SLOT_INPUT = 2;
constexpr f32 TEXEL_CENTER = 0.5f;
constexpr f32 BYTE_MAX = 255.0f;

void AddDiagnostic(
    std::vector<Diagnostic>& diagnostics,
    DiagnosticCode code,
    graph::NodeHandle node,
    u32 slot,
    std::string message
)
{
    Diagnostic diagnostic;
    diagnostic.m_Code = code;
    diagnostic.m_Node = node;
    diagnostic.m_Slot = slot;
    diagnostic.m_Message = std::move(message);
    diagnostics.push_back(std::move(diagnostic));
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
Vec4 MaskToType(Vec4 v, ValueType type)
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
    core::Array<graph::SocketHandle> m_From; // by input socket slot: the output feeding it, or a null handle
};

// False when the scratch allocator (the one `index.m_From` uses) is out of memory.
bool BuildLinkIndex(const graph::Graph& g, LinkIndex& index)
{
    core::Array<graph::LinkHandle> links(index.m_From.m_Allocator);
    if (!graph::ListLinks(g, links))
    {
        return false;
    }
    for (graph::LinkHandle link : links)
    {
        graph::LinkRecord linkRecord;
        graph::GetLink(g, link, &linkRecord);
        if (index.m_From.m_Count <= linkRecord.m_ToSocket.m_Index &&
            !core::SetCount(index.m_From, linkRecord.m_ToSocket.m_Index + 1))
        {
            return false;
        }
        index.m_From[linkRecord.m_ToSocket.m_Index] = linkRecord.m_FromSocket;
    }
    return true;
}

// Hash of the CSE key bytes (std::hash has no specialisation for strings with another allocator).
struct ByteKeyHash
{
    size_t operator()(const core::StdString& key) const
    {
        return std::hash<std::string_view>{}(std::string_view(key.data(), key.size()));
    }
};
} // namespace

const char* DiagnosticCodeName(DiagnosticCode code)
{
    static const char* const NAMES[] = { "UNKNOWN_KIND",      "SOCKET_MISMATCH", "NO_OUTPUT", "MULTIPLE_OUTPUTS",
                                         "UNLINKED_REQUIRED", "TYPE_MISMATCH",   "CYCLE",     "INVALID_IR",
                                         "NOT_CONSTANT", "OUT_OF_MEMORY", "NON_FINITE_CONSTANT" };
    static_assert(sizeof(NAMES) / sizeof(NAMES[0]) == static_cast<size_t>(DiagnosticCode::NON_FINITE_CONSTANT) + 1);
    return NAMES[static_cast<u32>(code)];
}

void SetDefault(SocketDefaults& defaults, graph::SocketHandle socket, Vec4 value)
{
    if (defaults.m_Value.size() <= socket.m_Index)
    {
        defaults.m_Value.resize(socket.m_Index + 1);
        defaults.m_IsSet.resize(socket.m_Index + 1, 0);
    }
    defaults.m_Value[socket.m_Index] = value;
    defaults.m_IsSet[socket.m_Index] = 1;
}

bool Lower(
    graph::Graph& g,
    const NodeCatalog& catalog,
    const SocketDefaults& defaults,
    const LowerOptions& options,
    Ir& ir,
    std::vector<Diagnostic>& diagnostics,
    core::Allocator scratch
)
{
    ir = Ir{};
    const size_t errorsBefore = diagnostics.size();
    std::span<const graph::NodeHandle> order;
    if (graph::TopologicalOrder(g, &order) != graph::Error::NONE)
    {
        AddDiagnostic(diagnostics, DiagnosticCode::CYCLE, {}, 0, "the graph has a cycle");
        return false;
    }
    // Temporaries on `scratch`; the per-node arrays are reused for every node (SetCount per node).
    LinkIndex links{ .m_From = core::Array<graph::SocketHandle>(scratch) };
    core::Array<u32> valueOfOutput(scratch); // by output socket slot
    core::Array<SocketType> typeOfOutput(scratch);
    core::Array<graph::SocketHandle> inputSockets(scratch);
    core::Array<graph::SocketHandle> outputSockets(scratch);
    core::Array<u32> arguments(scratch);
    const auto outOfMemory = [&]()
    {
        AddDiagnostic(diagnostics, DiagnosticCode::OUT_OF_MEMORY, {}, 0, "out of scratch memory while lowering");
        return false;
    };
    if (!BuildLinkIndex(g, links))
    {
        return outOfMemory();
    }
    u32 outputNodeCount = 0;

    for (graph::NodeHandle node : order)
    {
        graph::NodeRecord nodeRecord;
        graph::GetNode(g, node, &nodeRecord);
        if (nodeRecord.m_Kind >= catalog.Count())
        {
            AddDiagnostic
            (
                diagnostics,
                DiagnosticCode::UNKNOWN_KIND,
                node,
                0,
                "node kind " + std::to_string(nodeRecord.m_Kind) + " is not in the catalogue"
            );
            continue;
        }
        const u32 kind = nodeRecord.m_Kind;
        const std::string& name = catalog.m_Name[kind];
        const u32 inputBegin = catalog.m_InputBegin[kind];
        const u32 inputCount = catalog.m_InputCount[kind];
        const u32 outputBegin = catalog.m_OutputBegin[kind];
        const u32 outputCount = catalog.m_OutputCount[kind];

        // Sockets must match the kind: count and types, slot by slot.
        bool isShapeValid = !graph::IsValid(g, graph::FindSocket(g, node, graph::Direction::INPUT, inputCount)) &&
                            !graph::IsValid(g, graph::FindSocket(g, node, graph::Direction::OUTPUT, outputCount));
        core::Clear(inputSockets);
        core::Clear(outputSockets);
        if (!core::SetCount(inputSockets, inputCount) || !core::SetCount(outputSockets, outputCount))
        {
            return outOfMemory();
        }
        for (u32 slot = 0; slot < inputCount && isShapeValid; ++slot)
        {
            inputSockets[slot] = graph::FindSocket(g, node, graph::Direction::INPUT, slot);
            graph::SocketRecord socketRecord;
            isShapeValid =
                graph::GetSocket(g, inputSockets[slot], &socketRecord) == graph::Error::NONE &&
                socketRecord.m_Type == static_cast<graph::SocketTypeId>(catalog.m_Sockets.m_Type[inputBegin + slot]);
        }
        for (u32 slot = 0; slot < outputCount && isShapeValid; ++slot)
        {
            outputSockets[slot] = graph::FindSocket(g, node, graph::Direction::OUTPUT, slot);
            graph::SocketRecord socketRecord;
            isShapeValid =
                graph::GetSocket(g, outputSockets[slot], &socketRecord) == graph::Error::NONE &&
                socketRecord.m_Type == static_cast<graph::SocketTypeId>(catalog.m_Sockets.m_Type[outputBegin + slot]);
        }
        if (!isShapeValid)
        {
            AddDiagnostic
            (
                diagnostics,
                DiagnosticCode::SOCKET_MISMATCH,
                node,
                0,
                "the sockets of this node do not match its kind " + name
            );
            continue;
        }

        // Inputs: linked values (converted), or defaults as parameters / constants / attributes.
        core::Clear(arguments);
        if (!core::SetCount(arguments, inputCount, INVALID_VALUE))
        {
            return outOfMemory();
        }
        bool areInputsValid = true;
        u32 textureSlot = 0;
        for (u32 slot = 0; slot < inputCount; ++slot)
        {
            const u32 row = inputBegin + slot;
            const SocketType wantedType = catalog.m_Sockets.m_Type[row];
            const SourceRef source{ node, 0, static_cast<u8>(slot) };
            const graph::SocketHandle from = inputSockets[slot].m_Index < links.m_From.m_Count
                                                 ? links.m_From[inputSockets[slot].m_Index]
                                                 : graph::SocketHandle{};
            if (catalog.m_NodeOp[kind] == Op::TEXTURE && slot == TEXTURE_SLOT_INPUT)
            {
                // The slot picks a binding, so it is part of the shader text: a typed value, never a parameter or a link.
                if (graph::IsValid(g, from))
                {
                    AddDiagnostic
                    (
                        diagnostics,
                        DiagnosticCode::NOT_CONSTANT,
                        node,
                        slot,
                        std::string("input '") + catalog.m_Sockets.m_Name[row] + "' of " + name +
                            " is read when compiling; type a number instead of linking it"
                    );
                    areInputsValid = false;
                    continue;
                }
                const bool isSet = inputSockets[slot].m_Index < defaults.m_IsSet.size() &&
                                   defaults.m_IsSet[inputSockets[slot].m_Index];
                const f32 value = std::round
                (
                    isSet ? defaults.m_Value[inputSockets[slot].m_Index].m_X : catalog.m_Sockets.m_Default[row].m_X
                );
                textureSlot = value <= 0.0f                     ? 0u
                              : value >= TEXTURE_SLOT_COUNT - 1 ? TEXTURE_SLOT_COUNT - 1
                                                                : static_cast<u32>(value);
                continue;
            }
            if (graph::IsValid(g, from))
            {
                const u32 linkedValue =
                    from.m_Index < valueOfOutput.m_Count ? valueOfOutput[from.m_Index] : INVALID_VALUE;
                if (linkedValue == INVALID_VALUE)
                {
                    areInputsValid = false;  // the source node failed; it has its own diagnostic
                    continue;
                }
                const ValueType linkedType = ValueTypeOf(typeOfOutput[from.m_Index]);
                const ValueType neededType = ValueTypeOf(wantedType);
                if (linkedType == neededType)
                {
                    arguments[slot] = linkedValue;
                }
                else if (linkedType == ValueType::F1 && ComponentCount(neededType) > 1)
                {
                    arguments[slot] = AppendInstruction(ir, Op::SPLAT, neededType, { linkedValue }, 0, source);
                }
                else
                {
                    AddDiagnostic
                    (
                        diagnostics,
                        DiagnosticCode::TYPE_MISMATCH,
                        node,
                        slot,
                        std::string("input '") + catalog.m_Sockets.m_Name[row] + "' of " + name + " cannot take a " +
                            SocketTypeName(typeOfOutput[from.m_Index])
                    );
                    areInputsValid = false;
                }
                continue;
            }
            switch (catalog.m_Sockets.m_DefaultKind[row])
            {
                case DefaultKind::LINK_REQUIRED:
                    AddDiagnostic
                    (
                        diagnostics,
                        DiagnosticCode::REQUIRED_INPUT_UNLINKED,
                        node,
                        slot,
                        std::string("input '") + catalog.m_Sockets.m_Name[row] + "' of " + name + " must be connected"
                    );
                    areInputsValid = false;
                    break;
                case DefaultKind::ATTRIBUTE:
                    arguments[slot] = AppendInstruction
                    (
                        ir,
                        Op::ATTRIBUTE,
                        ValueTypeOf(wantedType),
                        {},
                        static_cast<u32>(catalog.m_Sockets.m_Attribute[row]),
                        source
                    );
                    break;
                case DefaultKind::VALUE:
                {
                    const bool isSet = inputSockets[slot].m_Index < defaults.m_IsSet.size() &&
                                       defaults.m_IsSet[inputSockets[slot].m_Index];
                    const Vec4 value = MaskToType
                    (
                        isSet ? defaults.m_Value[inputSockets[slot].m_Index] : catalog.m_Sockets.m_Default[row],
                        ValueTypeOf(wantedType)
                    );
                    if (options.m_BakeDefaults)
                    {
                        ir.m_Constants.push_back(value);
                        arguments[slot] = AppendInstruction
                        (
                            ir,
                            Op::CONSTANT,
                            ValueTypeOf(wantedType),
                            {},
                            static_cast<u32>(ir.m_Constants.size() - 1),
                            source
                        );
                    }
                    else
                    {
                        ir.m_Parameters.push_back(value);
                        ir.m_ParameterSource.push_back(source);
                        arguments[slot] = AppendInstruction
                        (
                            ir,
                            Op::PARAMETER,
                            ValueTypeOf(wantedType),
                            {},
                            static_cast<u32>(ir.m_Parameters.size() - 1),
                            source
                        );
                    }
                    break;
                }
            }
        }
        if (!areInputsValid)
        {
            continue;
        }

        if (catalog.m_NodeOp[kind] == Op::OUTPUT)
        {
            if (outputNodeCount++ == 0)
            {
                AppendInstruction(ir, Op::OUTPUT, ValueType::NONE, { arguments[0] }, 0, { node, 0, 0 });
            }
            else
            {
                AddDiagnostic
                (
                    diagnostics,
                    DiagnosticCode::MULTIPLE_OUTPUTS,
                    node,
                    0,
                    "more than one MaterialOutput node"
                );
            }
            continue;
        }
        for (u32 slot = 0; slot < outputCount; ++slot)
        {
            const u32 row = outputBegin + slot;
            const Op op = catalog.m_Sockets.m_Op[row];
            const ValueType type = ValueTypeOf(catalog.m_Sockets.m_Type[row]);
            const SourceRef source{ node, 1, static_cast<u8>(slot) };
            u32 linkedValue = INVALID_VALUE;
            if (op == Op::STRING_COUNT)  // pass
            {
                linkedValue = arguments[0];
            }
            else if (op == Op::TEXTURE)
            {
                const u32 scale =
                    AppendInstruction(ir, Op::SPLAT, ValueType::F2, { arguments[TEXTURE_SCALE_INPUT] }, 0, source);
                const u32 uv = AppendInstruction
                (
                    ir,
                    Op::MULTIPLY,
                    ValueType::F2,
                    { arguments[TEXTURE_UV_INPUT], scale },
                    0,
                    source
                );
                linkedValue = AppendInstruction(ir, Op::TEXTURE, type, { uv }, textureSlot, source);
            }
            else if (op == Op::ATTRIBUTE || op == Op::EXTRACT)
            {
                linkedValue =
                    op == Op::ATTRIBUTE
                        ? AppendInstruction(ir, Op::ATTRIBUTE, type, {}, catalog.m_Sockets.m_Immediate[row], source)
                        : AppendInstruction
                          (
                              ir,
                              Op::EXTRACT,
                              type,
                              { arguments[0] },
                              catalog.m_Sockets.m_Immediate[row],
                              source
                          );
            }
            else
            {
                linkedValue =
                    EmitArgs(ir, op, type, arguments.m_Items, inputCount, catalog.m_Sockets.m_Immediate[row], source);
            }
            if (valueOfOutput.m_Count <= outputSockets[slot].m_Index &&
                (!core::SetCount(valueOfOutput, outputSockets[slot].m_Index + 1, INVALID_VALUE) ||
                 !core::SetCount(typeOfOutput, outputSockets[slot].m_Index + 1, SocketType::FLOAT)))
            {
                return outOfMemory();
            }
            valueOfOutput[outputSockets[slot].m_Index] = linkedValue;
            typeOfOutput[outputSockets[slot].m_Index] = catalog.m_Sockets.m_Type[row];
        }
    }
    if (outputNodeCount == 0)
    {
        AddDiagnostic(diagnostics, DiagnosticCode::NO_OUTPUT, {}, 0, "the material has no MaterialOutput node");
    }
    if (diagnostics.size() == errorsBefore)
    {
        std::string error;
        if (!ValidateIr(ir, &error))
        {
            AddDiagnostic(diagnostics, DiagnosticCode::INVALID_IR, {}, 0, error);
        }
    }
    return diagnostics.size() == errorsBefore;
}

namespace
{
constexpr u32 NO_ARGUMENT_COUNT = 0xffffffffu;  // ExpectedArgumentCount: the operation takes whatever its type rules say

// The number of arguments an operation takes, from the operation and (for a call) its builtin.
u32 ExpectedArgumentCount(Op op, u32 immediate)
{
    switch (op)
    {
        case Op::CONSTANT:
        case Op::PARAMETER:
        case Op::ATTRIBUTE:
            return 0;
        case Op::SPLAT:
        case Op::SATURATE:
        case Op::NORMALIZE:
        case Op::EXTRACT:
        case Op::OUTPUT:
        case Op::TEXTURE:
            return 1;
        case Op::ADD:
        case Op::SUBTRACT:
        case Op::MULTIPLY:
        case Op::DIVIDE:
        case Op::POWER:
        case Op::DOT:
            return 2;
        case Op::MIX:
        case Op::COMBINE_XYZ:
            return 3;
        case Op::SURFACE:
            return SURFACE_FIELD_COUNT;
        case Op::CALL:
            return immediate == static_cast<u32>(Builtin::CHECKER) ? 2 : 3;  // FRESNEL_SCHLICK: ior, normal, view
        default:
            return NO_ARGUMENT_COUNT;
    }
}
}  // namespace

bool ValidateIr(const Ir& ir, std::string* error)
{
    auto fail = [&](u32 i, const char* what)
    {
        if (error)
        {
            *error = "instruction %" + std::to_string(i) + " (" + OpKeyword(ir.m_Op[i]) + "): " + what;
        }
        return false;
    };
    u32 outputCount = 0;
    for (u32 i = 0; i < ir.Count(); ++i)
    {
        const Op op = ir.m_Op[i];
        const ValueType type = ir.m_Type[i];
        for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
        {
            if (Argument(ir, i, a) >= i)
            {
                return fail(i, "argument not defined before use");
            }
        }
        auto argType = [&](u32 a)
        {
            return ir.m_Type[Argument(ir, i, a)];
        };
        auto hasArgumentCount = [&](u32 n)
        {
            return ir.m_ArgumentCount[i] == n;
        };
        // The immediate of a call selects its arity, so it is checked before the arity.
        if (op == Op::CALL && ir.m_Immediate[i] >= static_cast<u32>(Builtin::STRING_COUNT))
        {
            return fail(i, "builtin index out of range");
        }
        const u32 expectedArgumentCount = ExpectedArgumentCount(op, ir.m_Immediate[i]);
        if (expectedArgumentCount != NO_ARGUMENT_COUNT && !hasArgumentCount(expectedArgumentCount))
        {
            return fail(i, "wrong number of arguments for this operation");
        }
        switch (op)
        {
            case Op::ATTRIBUTE:
                if (ir.m_Immediate[i] >= static_cast<u32>(Attribute::STRING_COUNT))
                {
                    return fail(i, "attribute index out of range");
                }
                break;
            case Op::EXTRACT:
                if (ir.m_Immediate[i] >= ComponentCount(argType(0)))
                {
                    return fail(i, "component outside the argument's vector");
                }
                break;
            case Op::CONSTANT:
                if (ir.m_Immediate[i] >= ir.m_Constants.size())
                {
                    return fail(i, "constant index out of range");
                }
                break;
            case Op::PARAMETER:
                if (ir.m_Immediate[i] >= ir.m_Parameters.size())
                {
                    return fail(i, "parameter slot out of range");
                }
                break;
            case Op::ADD:
            case Op::SUBTRACT:
            case Op::MULTIPLY:
            case Op::DIVIDE:
            case Op::POWER:
                if (!hasArgumentCount(2) || argType(0) != type || argType(1) != type)
                {
                    return fail(i, "needs two arguments of the result type");
                }
                break;
            case Op::MIX:
                if (!hasArgumentCount(3) || argType(0) != ValueType::F1 || argType(1) != type || argType(2) != type)
                {
                    return fail(i, "needs (f1 factor, a, b) of the result type");
                }
                break;
            case Op::DOT:
                if (!hasArgumentCount(2) || type != ValueType::F1 || argType(0) != argType(1))
                {
                    return fail(i, "needs two equal vector arguments and an f1 result");
                }
                break;
            case Op::SPLAT:
                if (!hasArgumentCount(1) || argType(0) != ValueType::F1)
                {
                    return fail(i, "needs one f1 argument");
                }
                break;
            case Op::SURFACE:
                if (!hasArgumentCount(SURFACE_FIELD_COUNT) || type != ValueType::SURFACE)
                {
                    return fail(i, "needs the surface fields");
                }
                break;
            case Op::TEXTURE:
                if (!hasArgumentCount(1) || argType(0) != ValueType::F2 || ir.m_Immediate[i] >= TEXTURE_SLOT_COUNT ||
                    (type != ValueType::F3 && type != ValueType::F4))
                {
                    return fail(i, "needs one f2 uv, a slot below TEXTURE_SLOT_COUNT and an f3 / f4 result");
                }
                break;
            case Op::OUTPUT:
                if (!hasArgumentCount(1) || argType(0) != ValueType::SURFACE)
                {
                    return fail(i, "needs one surface argument");
                }
                ++outputCount;
                break;
            default:
                break;
        }
    }
    if (outputCount != 1)
    {
        if (error)
        {
            *error = "the IR needs exactly one output, has " + std::to_string(outputCount);
        }
        return false;
    }
    return true;
}

bool CheckFiniteConstants(const Ir& ir, std::vector<Diagnostic>& diagnostics)
{
    const auto isFinite = [](const Vec4& value)
    {
        return std::isfinite(value.m_X) && std::isfinite(value.m_Y) && std::isfinite(value.m_Z) &&
               std::isfinite(value.m_W);
    };
    const size_t errorsBefore = diagnostics.size();
    for (u32 i = 0; i < ir.Count(); ++i)
    {
        if (ir.m_Op[i] == Op::CONSTANT && !isFinite(ir.m_Constants[ir.m_Immediate[i]]))
        {
            // An output slot is reported as slot 0: the diagnostic's slot is an input slot, and the node is what matters.
            AddDiagnostic(
                diagnostics,
                DiagnosticCode::NON_FINITE_CONSTANT,
                ir.m_Source[i].m_Node,
                ir.m_Source[i].m_IsOutput ? 0 : ir.m_Source[i].m_Slot,
                "the value is infinite or not a number (for example 0 raised to a negative power)"
            );
        }
    }
    for (u32 p = 0; p < ir.m_Parameters.size(); ++p)
    {
        if (!isFinite(ir.m_Parameters[p]))
        {
            AddDiagnostic(
                diagnostics,
                DiagnosticCode::NON_FINITE_CONSTANT,
                ir.m_ParameterSource[p].m_Node,
                ir.m_ParameterSource[p].m_Slot,
                "this input holds a value that is infinite or not a number"
            );
        }
    }
    return diagnostics.size() == errorsBefore;
}

OptimizeStats Optimize(Ir& ir, core::Allocator scratch)
{
    OptimizeStats stats;
    const u32 count = ir.Count();
    core::Array<u32> remap(scratch);
    core::Array<u8> live(scratch);
    core::Array<u32> newId(scratch);
    core::Array<u32> newParameterSlot(scratch);
    if (!core::SetCount(remap, count) || !core::SetCount(live, count, u8{ 0 }) ||
        !core::SetCount(newId, count, INVALID_VALUE) ||
        !core::SetCount(newParameterSlot, ir.m_Parameters.size(), INVALID_VALUE))
    {
        return stats;  // out of scratch memory: the IR is left unoptimised (still valid)
    }
    core::StdUnorderedMap<core::StdString, u32, ByteKeyHash> seen(
        count, ByteKeyHash{}, std::equal_to<core::StdString>{},
        core::StdAllocator<std::pair<const core::StdString, u32>>(scratch));
    core::StdString key{ core::StdAllocator<char>(scratch) };
    for (u32 i = 0; i < count; ++i)
    {
        remap[i] = i;
        for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
        {
            u32& arg = ir.m_Arguments[ir.m_ArgumentBegin[i] + a];
            arg = remap[arg];
        }
        const Op op = ir.m_Op[i];
        // Fold: every argument is a constant and the op is pure arithmetic.
        const bool isFoldable = op != Op::CONSTANT && op != Op::PARAMETER && op != Op::ATTRIBUTE && op != Op::SURFACE &&
                                op != Op::OUTPUT && op != Op::TEXTURE && ir.m_ArgumentCount[i] > 0;
        bool areArgumentsConstant = isFoldable;
        for (u32 a = 0; a < ir.m_ArgumentCount[i] && areArgumentsConstant; ++a)
        {
            areArgumentsConstant = ir.m_Op[Argument(ir, i, a)] == Op::CONSTANT;
        }
        if (areArgumentsConstant)
        {
            Vec4 args[SURFACE_FIELD_COUNT];
            for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
            {
                args[a] = ir.m_Constants[ir.m_Immediate[Argument(ir, i, a)]];
            }
            ir.m_Constants.push_back(EvaluateOp(op, ir.m_Type[i], ir.m_Immediate[i], args, ir.m_ArgumentCount[i]));
            ir.m_Op[i] = Op::CONSTANT;
            ir.m_Immediate[i] = static_cast<u32>(ir.m_Constants.size() - 1);
            ir.m_ArgumentCount[i] = 0;
            ++stats.m_Folded;
        }
        // CSE: same op, type, immediate (constant value for CONST) and arguments.
        if (ir.m_Op[i] == Op::OUTPUT || ir.m_Op[i] == Op::PARAMETER)
        {
            continue;  // parameters are separate edit slots even with equal values
        }
        key.assign(reinterpret_cast<const char*>(&ir.m_Op[i]), 1);
        key.append(reinterpret_cast<const char*>(&ir.m_Type[i]), 1);
        if (ir.m_Op[i] == Op::CONSTANT)
        {
            key.append(reinterpret_cast<const char*>(&ir.m_Constants[ir.m_Immediate[i]]), sizeof(Vec4));
        }
        else
        {
            key.append(reinterpret_cast<const char*>(&ir.m_Immediate[i]), sizeof(u32));
        }
        for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
        {
            const u32 arg = Argument(ir, i, a);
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
    for (u32 i = count; i-- > 0;)
    {
        if (ir.m_Op[i] == Op::OUTPUT)
        {
            live[i] = 1;
        }
        if (live[i])
        {
            for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
            {
                live[Argument(ir, i, a)] = 1;
            }
        }
    }
    Ir out;
    out.m_Op.reserve(count);
    for (u32 i = 0; i < count; ++i)
    {
        if (!live[i])
        {
            ++stats.m_Removed;
            continue;
        }
        u32 immediate = ir.m_Immediate[i];
        if (ir.m_Op[i] == Op::CONSTANT)
        {
            out.m_Constants.push_back(ir.m_Constants[immediate]);
            immediate = static_cast<u32>(out.m_Constants.size() - 1);
        }
        else if (ir.m_Op[i] == Op::PARAMETER)
        {
            if (newParameterSlot[immediate] == INVALID_VALUE)
            {
                newParameterSlot[immediate] = static_cast<u32>(out.m_Parameters.size());
                out.m_Parameters.push_back(ir.m_Parameters[immediate]);
                out.m_ParameterSource.push_back(ir.m_ParameterSource[immediate]);
            }
            immediate = newParameterSlot[immediate];
        }
        u32 args[SURFACE_FIELD_COUNT];
        for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
        {
            args[a] = newId[Argument(ir, i, a)];
        }
        newId[i] = EmitArgs(out, ir.m_Op[i], ir.m_Type[i], args, ir.m_ArgumentCount[i], immediate, ir.m_Source[i]);
    }
    stats.m_ParametersRemoved = static_cast<u32>(ir.m_Parameters.size() - out.m_Parameters.size());
    ir = std::move(out);
    return stats;
}

Vec4 EvaluateOp(Op op, ValueType type, u32 immediate, const Vec4* arguments, u32 /*argCount: each op knows its arity*/)
{
    Vec4 result;
    switch (op)
    {
        case Op::SPLAT:
            result = { arguments[0].m_X, arguments[0].m_X, arguments[0].m_X, arguments[0].m_X };
            break;
        case Op::ADD:
            result = PerComponent
            (
                arguments[0],
                arguments[1],
                [](f32 x, f32 y)
                {
                    return x + y;
                }
            );
            break;
        case Op::SUBTRACT:
            result = PerComponent
            (
                arguments[0],
                arguments[1],
                [](f32 x, f32 y)
                {
                    return x - y;
                }
            );
            break;
        case Op::MULTIPLY:
            result = PerComponent
            (
                arguments[0],
                arguments[1],
                [](f32 x, f32 y)
                {
                    return x * y;
                }
            );
            break;
        case Op::DIVIDE:
            result = PerComponent
            (
                arguments[0],
                arguments[1],
                [](f32 x, f32 y)
                {
                    return y != 0.0f ? x / y : 0.0f;
                }
            );
            break;
        case Op::POWER:
            result = PerComponent
            (
                arguments[0],
                arguments[1],
                [](f32 x, f32 y)
                {
                    return std::pow(x > 0.0f ? x : 0.0f, y);
                }
            );
            break;
        case Op::SATURATE:
            result = { Saturate(arguments[0].m_X),
                       Saturate(arguments[0].m_Y),
                       Saturate(arguments[0].m_Z),
                       Saturate(arguments[0].m_W) };
            break;
        case Op::MIX:
        {
            const f32 t = arguments[0].m_X;
            result = PerComponent
            (
                arguments[1],
                arguments[2],
                [t](f32 x, f32 y)
                {
                    return x + (y - x) * t;
                }
            );
            break;
        }
        case Op::DOT:
            result = { Dot4(arguments[0], arguments[1]), 0.0f, 0.0f, 0.0f };
            break;
        case Op::NORMALIZE:
        {
            const f32 length = std::sqrt(Dot4(arguments[0], arguments[0]));
            result = length > 0.0f ? Vec4{ arguments[0].m_X / length,
                                           arguments[0].m_Y / length,
                                           arguments[0].m_Z / length,
                                           arguments[0].m_W / length }
                                   : Vec4{};
            break;
        }
        case Op::COMBINE_XYZ:
            result = { arguments[0].m_X, arguments[1].m_X, arguments[2].m_X, 0.0f };
            break;
        case Op::EXTRACT:
            result = { Component(arguments[0], immediate), 0.0f, 0.0f, 0.0f };
            break;
        case Op::CALL:
            if (immediate == static_cast<u32>(Builtin::CHECKER))
            {
                const f32 scale = arguments[1].m_X;
                const f32 sum = std::floor(arguments[0].m_X * scale) + std::floor(arguments[0].m_Y * scale);
                const f32 c = (sum - 2.0f * std::floor(sum * 0.5f)) > 0.5f ? CHECKER_LIGHT : CHECKER_DARK;
                result = { c, c, c, 0.0f };
            }
            else
            {
                const f32 ior = arguments[0].m_X;
                const f32 f = (ior - 1.0f) / (ior + 1.0f);
                const f32 f0 = f * f;
                const f32 cosTheta = Saturate(Dot4(arguments[1], arguments[2]));
                result = { f0 + (1.0f - f0) * std::pow(1.0f - cosTheta, FRESNEL_EXPONENT), 0.0f, 0.0f, 0.0f };
            }
            break;
        default:
            break;
    }
    return MaskToType(result, type);
}

Vec4 SampleTexture(const Rgba8Image& texture, f32 u, f32 v)
{
    if (!texture.m_Rgba8 || texture.m_Width == 0 || texture.m_Height == 0)
    {
        return { 1.0f, 1.0f, 1.0f, 1.0f };
    }
    const i64 w = texture.m_Width;
    const i64 h = texture.m_Height;
    const f32 tu = u * static_cast<f32>(w) - TEXEL_CENTER;
    const f32 tv = v * static_cast<f32>(h) - TEXEL_CENTER;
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
    const MaterialInputs& inputs,
    const std::vector<Vec4>& params,
    std::vector<Vec4>& values,
    MaterialSurface* surface
)
{
    const std::vector<Vec4>& parameterValues = params.empty() ? ir.m_Parameters : params;
    values.assign(ir.Count(), Vec4{});
    Vec4 args[SURFACE_FIELD_COUNT];
    for (u32 i = 0; i < ir.Count(); ++i)
    {
        const Op op = ir.m_Op[i];
        const ValueType type = ir.m_Type[i];
        switch (op)
        {
            case Op::CONSTANT:
                values[i] = ir.m_Constants[ir.m_Immediate[i]];
                break;
            case Op::PARAMETER:
                values[i] = MaskToType
                (
                    ir.m_Immediate[i] < parameterValues.size() ? parameterValues[ir.m_Immediate[i]] : Vec4{},
                    type
                );
                break;
            case Op::ATTRIBUTE:
            {
                const Attribute attribute = static_cast<Attribute>(ir.m_Immediate[i]);
                const Vec4& v = attribute == Attribute::UV         ? inputs.m_Uv
                                : attribute == Attribute::NORMAL   ? inputs.m_Normal
                                : attribute == Attribute::POSITION ? inputs.m_Position
                                                                   : inputs.m_ViewDirection;
                values[i] = MaskToType(v, type);
                break;
            }
            case Op::TEXTURE:
            {
                const Vec4& uv = values[Argument(ir, i, 0)];
                const Rgba8Image white{};
                const Rgba8Image& texture = inputs.m_Textures ? inputs.m_Textures[ir.m_Immediate[i]] : white;
                values[i] = MaskToType(SampleTexture(texture, uv.m_X, uv.m_Y), type);
                break;
            }
            case Op::SURFACE:
            case Op::OUTPUT:
                break;  // records, not values
            default:
                for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
                {
                    args[a] = values[Argument(ir, i, a)];
                }
                values[i] = EvaluateOp(op, type, ir.m_Immediate[i], args, ir.m_ArgumentCount[i]);
                break;
        }
        if (op == Op::OUTPUT && surface)
        {
            const u32 surfaceValue = Argument(ir, i, 0);
            auto field = [&](SurfaceField f)
            {
                return values[Argument(ir, surfaceValue, static_cast<u32>(f))];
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
