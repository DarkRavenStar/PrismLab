// Source/Material/Compiler.h
// Material compiler front and middle: engine::graph document -> IR (Lower) -> checks (ValidateIR) -> Optimize
// (constant folding, CSE, DCE) -> CPU interpreter (Interpret, reference) or HLSL (HLSLBackend.h).
// USAGE:
//   material::SocketDefaults defaults;                       // values the user typed into unlinked inputs (by socket slot)
//   material::IR ir; std::vector<material::Diagnostic> diags;
//   if (material::Lower(graph, catalogue, defaults, {}, ir, diags)) { material::Optimize(ir); ... }
//   for (const material::Diagnostic& d : diags) { ShowOnNode(d.m_Node, d.m_Slot, d.m_Message); }
// MEMORY: every temporary of Lower and Optimize comes from the `scratch` allocator (a per-thread scratch arena from
//   core::ScratchScope, or the heap in AllocatorMode::GLOBAL); the results (IR, diagnostics) use the heap.
//   The overloads without `scratch` use core::HeapAllocator().
// CALLED BY: tests, the shader service user (editor preview, renderer), the material benchmark.

#pragma once

#include <span>
#include <string>
#include <vector>

#include "Core/Allocator.h"
#include "Graph/Graph.h"
#include "Material/IR.h"
#include "Material/NodeCatalog.h"
#include "Reflect/MetaTags.h"

namespace material
{
	enum class DiagnosticCode : u8
	{
		UNKNOWN_TYPE, // node type is not a catalogue row
		SOCKET_MISMATCH, // the node's sockets do not match its type (count or type)
		NO_OUTPUT, // no MaterialOutput node
		MULTIPLE_OUTPUTS, // more than one MaterialOutput node
		REQUIRED_INPUT_UNLINKED, // a surface input without a link
		TYPE_MISMATCH, // a link the conversion rules do not allow (graphs loaded with AddLinkUnchecked)
		CYCLE, // the graph has a cycle
		INVALID_IR, // ValidateIR found a broken instruction (a compiler bug)
		NOT_CONSTANT, // an input read at compile time (ImageTexture slot) has a link
		OUT_OF_MEMORY, // the scratch allocator ran out
		NON_FINITE_CONSTANT, // a constant, parameter or texture slot is infinite or NaN (overflow folds to infinity)
		TEXTURE_SLOT_CLAMPED, // a typed texture slot outside 0 .. TEXTURE_SLOT_COUNT - 1 was moved to the nearest slot
		TOO_MANY_INSTRUCTIONS, // more than MAX_SHADER_INSTRUCTIONS: compiling it could overflow the thread's stack
	};

	// DXC compiling the generated HLSL to DXIL uses stack in proportion to the instructions, most when they are one chain of
	// operations. Measured peaks: a chain of sin calls, 12,011 instructions 1,332 KiB and 30,011 3,300 KiB (113 bytes each);
	// a chain of adds with a parameter each, 20,011 1,114 KiB; a wide tree of 15,010 with a chain of only 18, 566 KiB.
	// SPIR-V stays near 118 KiB. Rounded up per instruction:
	inline constexpr u32 SHADER_COMPILE_STACK_BYTES_PER_INSTRUCTION = 116;

	// The most instructions a material may have. Compiler.cpp asserts that this many take at most half of a job thread's
	// stack (jobs::JOB_THREAD_STACK_BYTES): change either number and the other is checked.
	inline constexpr u32 MAX_SHADER_INSTRUCTIONS = 30000;

	// An ERROR makes Lower fail; a WARNING reports something the compiler repaired and leaves the result usable.
	enum class DiagnosticSeverity : u8
	{
		ERROR,
		WARNING,
	};

	struct Diagnostic
	{
		DiagnosticCode m_Code = DiagnosticCode::UNKNOWN_TYPE;
		DiagnosticSeverity m_Severity = DiagnosticSeverity::ERROR;
		graph::NodeHandle m_Node{};
		u32 m_Slot = 0; // input slot where it applies
		std::string m_Message{};
	};

	const char* DiagnosticCodeName(DiagnosticCode code);

	// How many of `diagnostics` are errors (warnings are not counted): the number a UI shows as "errors".
	u32 CountErrorDiagnostics(const std::vector<Diagnostic>& diagnostics);

	// Per-socket values the user set (indexed by graph socket slot, SocketHandle::index); unset sockets use the
	// catalogue default.
	struct SocketDefaults
	{
		std::vector<Vec4> m_Value{};
		std::vector<u8> m_IsSet{};
	};

	void SetDefault(SocketDefaults& defaults, graph::SocketHandle socket, Vec4 value);

	struct LowerOptions
	{
		// false (editor): unlinked inputs become PARAM slots in the constant buffer, so value edits need no recompile.
		// true (final build): they become constants and fold away.
		bool m_BakeDefaults = false;
		// Optional per-node-slot bypass flags (indexed by NodeHandle::m_Index; non-zero = bypassed).
		// A bypassed node passes its first linked type-compatible input straight through to each output; with none linked, its
		// first type-compatible input (Compiler.cpp FindBypassValue).
		std::span<const u8> m_IsBypassed{};
		// Optional, written by Lower: the instruction that holds the first output of each node, by node slot. A node that hands
		// a linked input on has no instruction of its own. The caller fills the rows with INVALID_VALUE before.
		std::span<u32> m_FirstOutputValues{};
	};

	// Returns false when there are errors (each one a Diagnostic with node and slot); `ir` is then incomplete.
	// Warnings (DiagnosticSeverity::WARNING) are added to `diagnostics` too and do not make it return false.
	// Lower writes to `graph` (it rebuilds the cached topological order),
	// so two threads must not lower the same graph at once, nor lower it while another thread reads it;
	// give each thread its own graph or take a lock.
	bool Lower
	(
		graph::Graph& graph,
		const NodeCatalog& catalogue,
		const SocketDefaults& defaults,
		const LowerOptions& options,
		IR& ir,
		std::vector<Diagnostic>& diagnostics,
		core::Allocator scratch
	);

	inline bool Lower(
		graph::Graph& graph,
		const NodeCatalog& catalogue,
		const SocketDefaults& defaults,
		const LowerOptions& options,
		IR& ir,
		std::vector<Diagnostic>& diagnostics
	)
	{
		return Lower(graph, catalogue, defaults, options, ir, diagnostics, core::HeapAllocator());
	}

	// Structural checks: arguments defined before use, argument count and types, the immediate of every operation (attribute,
	// component, builtin, slot, index) in range, exactly one OUTPUT last-reachable.
	bool ValidateIR(const IR& ir, std::string* error);

	// Adds one NON_FINITE_CONSTANT diagnostic per constant or parameter that is infinite or NaN, on the node it came from.
	// Run it after Optimize (folding creates most of them; dead constants are gone by then) and before EmitHLSL: the HLSL text
	// has no spelling for those values. True when every constant is finite.
	bool CheckFiniteConstants(const IR& ir, std::vector<Diagnostic>& diagnostics);

	META_STRUCT(inspect, stats)

	struct OptimizeStats
	{
		u32 m_Folded = 0;
		u32 m_Merged = 0; // common subexpressions
		u32 m_Removed = 0; // dead instructions
		u32 m_ParametersRemoved = 0;
	};

	// Constant folding and CSE in one forward pass, then DCE with compaction (values and parameter slots renumbered).
	// Out of scratch memory: returns zero stats and leaves `ir` unoptimised (still valid).
	OptimizeStats Optimize(IR& ir, core::Allocator scratch);

	// The same, compacting into `spare` (its memory reused) and then swapping the two, so `spare` ends up holding the
	// unoptimised IR. A caller that keeps both between compiles (Editor/MaterialDocument.cpp) takes nothing from the heap once
	// their capacities have settled. `spare` may be `ir` itself: Optimize then compacts through a spare of its own.
	OptimizeStats Optimize(IR& ir, IR& spare, core::Allocator scratch);

	inline OptimizeStats Optimize(IR& ir)
	{
		return Optimize(ir, core::HeapAllocator());
	}

	// ---- CPU reference interpreter

	// An RGBA8 image for the interpreter's TEXTURE op: rows top to bottom, uv (0, 0) = first texel (as on the GPU).
	struct RGBA8Image
	{
		// m_Width * m_Height * 4 bytes; nullptr = the renderer's 1 x 1 white
		const u8* m_Rgba8 = nullptr;
		u32 m_Width = 0;
		u32 m_Height = 0;
	};

	// Bilinear, repeat, texel centres at (i + 0.5) / size: the renderer's linear / repeat sampler. Values 0..1 (x = red).
	Vec4 SampleTexture(const RGBA8Image& texture, f32 u, f32 v);

	struct MaterialInputs
	{
		Vec4 m_Uv; // xy
		Vec4 m_Normal; // xyz, normalised
		Vec4 m_Position; // xyz
		Vec4 m_ViewDirection; // xyz, normalised
		// TEXTURE_SLOT_COUNT entries bound to the slots; nullptr = every slot white
		const RGBA8Image* m_Textures = nullptr;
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

	// geometry_opacity from here up: the surface covers everything behind it.
	inline constexpr f32 FULL_OPACITY = 1.0f;

	// False when the surface's geometry_opacity can be below FULL_OPACITY: it is computed from inputs, or it is a value
	// below. A parameter is judged by its value, so an edit can change the answer without changing the shader text. `ir`
	// must have passed ValidateIR.
	bool IsSurfaceOpaque(const IR& ir);

	// Evaluates every instruction (values[i] = value i) and fills `surface` from OUTPUT.
	// `params` overrides ir.m_Parameters when not empty (the live constant buffer).
	void Interpret
	(
		const IR& ir,
		const MaterialInputs& inputs,
		const std::vector<Vec4>& parameters,
		std::vector<Vec4>& values,
		MaterialSurface* surface
	);

	// One operation on concrete values (shared by the interpreter and constant folding).
	Vec4 EvaluateOp(Op op, ValueType type, u32 immediate, const Vec4* arguments, u32 argumentCount);
} // namespace material
