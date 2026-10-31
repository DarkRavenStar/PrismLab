// source/material/compiler.h
// Material compiler front and middle: engine::graph document -> IR (Lower) -> checks (ValidateIr) -> Optimize
// (constant folding, CSE, DCE) -> CPU interpreter (Interpret, reference) or HLSL (hlsl.h).
// USAGE:
//   material::SocketDefaults defaults;                       // values the user typed into unlinked inputs (by socket slot)
//   material::Ir ir; std::vector<material::Diagnostic> diags;
//   if (material::Lower(graph, catalogue, defaults, {}, ir, diags)) { material::Optimize(ir); ... }
//   for (const material::Diagnostic& d : diags) { ShowOnNode(d.m_Node, d.m_Slot, d.m_Message); }
// CALLED BY: tests, the shader service user (editor preview, render session), the material benchmark.
#pragma once

#include <string>
#include <vector>

#include <graph/graph.h>
#include <material/catalogue.h>
#include <material/ir.h>

namespace material
{
enum class DiagCode : u8
{
    UNKNOWN_KIND,  // node kind is not a catalogue row
    SOCKET_MISMATCH,  // the node's sockets do not match its kind (count or type)
    NO_OUTPUT,  // no MaterialOutput node
    MULTIPLE_OUTPUTS,  // more than one MaterialOutput node
    UNLINKED_REQUIRED,  // a surface input without a link
    TYPE_MISMATCH,  // a link the conversion rules do not allow (graphs loaded with AddLinkUnchecked)
    CYCLE,  // the graph has a cycle
    INVALID_IR,  // ValidateIr found a broken instruction (a compiler bug)
};

struct Diagnostic
{
    DiagCode m_Code = DiagCode::UNKNOWN_KIND;
    graph::NodeHandle m_Node{};
    u32 m_Slot = 0;  // input slot where it applies
    std::string m_Message{};
};

const char* DiagName(DiagCode code);

// Per-socket values the user set (indexed by graph socket slot, SocketHandle::index); unset sockets use the
// catalogue default.
struct SocketDefaults
{
    std::vector<Vec4> m_Value{};
    std::vector<u8> m_Set{};
};
void SetDefault(SocketDefaults& defaults, graph::SocketHandle socket, Vec4 value);

struct LowerOptions
{
    // false (editor): unlinked inputs become PARAM slots in the constant buffer, so value edits need no recompile.
    // true (final build): they become constants and fold away.
    bool m_BakeDefaults = false;
};

// Returns false when there are errors (each one a Diagnostic with node and slot); `ir` is then incomplete.
bool Lower(
    graph::Graph& graph,
    const Catalogue& catalogue,
    const SocketDefaults& defaults,
    const LowerOptions& options,
    Ir& ir,
    std::vector<Diagnostic>& diagnostics
);

// Structural checks: arguments defined before use, argument types, exactly one OUTPUT last-reachable.
bool ValidateIr(const Ir& ir, std::string* error);

struct OptimizeStats
{
    u32 m_Folded = 0;
    u32 m_Merged = 0;  // common subexpressions
    u32 m_Removed = 0;  // dead instructions
    u32 m_ParamsRemoved = 0;
};

// Constant folding and CSE in one forward pass, then DCE with compaction (values and parameter slots renumbered).
OptimizeStats Optimize(Ir& ir);

// ---- CPU reference interpreter

struct ShadingInputs
{
    Vec4 m_Uv;  // xy
    Vec4 m_Normal;  // xyz, normalised
    Vec4 m_Position;  // xyz
    Vec4 m_View;  // xyz, normalised
};

struct MaterialSurface
{
    Vec4 m_BaseColor;
    f32 m_BaseMetalness = 0.0f;
    f32 m_SpecularRoughness = 0.0f;
    f32 m_SpecularIor = 0.0f;
    Vec4 m_EmissionColor;
    Vec4 m_GeometryNormal;
    f32 m_GeometryOpacity = 0.0f;
};

// Evaluates every instruction (values[i] = value i, also for the term inspector) and fills `surface` from OUTPUT.
// `params` overrides ir.m_Params when not empty (the live constant buffer).
void Interpret(
    const Ir& ir,
    const ShadingInputs& inputs,
    const std::vector<Vec4>& params,
    std::vector<Vec4>& values,
    MaterialSurface* surface
);

// One operation on concrete values (shared by the interpreter and constant folding).
Vec4 EvaluateOp(Op op, ValueType type, u32 imm, const Vec4* args, u32 argCount);
}  // namespace material
