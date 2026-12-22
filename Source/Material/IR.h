// Source/Material/IR.h
// Material IR: SSA in SOA tables. Instruction i defines value i; operands are earlier values (indices into the same
// table) listed in m_Arguments. Every instruction keeps the graph node and socket it came from (diagnostics, term inspector).
// USAGE: produced by Lower (Compiler.h), rewritten by Optimize, read by Interpret, EmitHLSL and DumpIR.

#pragma once

#include <span>
#include <string>
#include <vector>

#include "Core/Array.h"
#include "Core/BasicTypes.h"
#include "Graph/GraphTypes.h"

namespace material
{
	// Value types of the IR (and of node sockets; COLOR and VEC3 share F3 in the IR).
	enum class ValueType : u8
	{
		F1,
		F2,
		F3,
		F4,
		SURFACE, // the OpenPBR surface record (SURFACE_FIELD_COUNT values)
		NONE, // OUTPUT
	};

	// Socket types of the catalogue; the numeric values are the graph::SocketTypeID of a material graph.
	enum class SocketType : u8
	{
		FLOAT,
		VEC2,
		VEC3,
		COLOR,
		SURFACE,
		COUNT,
	};

	enum class Op : u8
	{
		CONSTANT, // m_Immediate: index into IR::m_Constants
		PARAMETER, // m_Immediate: parameter slot (placed by PlaceParameters); editable without recompiling
		ATTRIBUTE, // m_Immediate: Attribute
		SPLAT, // F1 -> FN broadcast, or F3/F4 type change (COLOR <-> VEC3 is free)
		ADD,
		SUBTRACT,
		MULTIPLY,
		DIVIDE, // division by zero gives 0
		POWER, // base clamped to >= 0
		SATURATE,
		ABSOLUTE,
		SQUARE_ROOT, // a negative input gives 0
		MINIMUM,
		MAXIMUM,
		SINE, // radians
		COSINE, // radians
		FLOOR,
		FRACTION, // value - floor(value), so never negative
		SMOOTH_STEP, // args: value, low, high; 1 from high up, else 0 up to low, else a Hermite ramp
		REMAP, // args: value, from low, from high, to low, to high; not clamped; an empty source range gives to low
		MIX, // args: factor (F1), a, b
		DOT,
		LENGTH, // vector -> F1
		NORMALIZE, // zero vector stays zero
		COMBINE_XYZ, // args: x, y, z
		EXTRACT, // m_Immediate: component 0..3
		CALL, // m_Immediate: Builtin
		SURFACE, // args: the SURFACE_FIELD_COUNT surface inputs in OpenPBR order
		OUTPUT, // args: the surface; exactly one per IR
		TEXTURE, // args: uv (F2); m_Immediate: texture slot 0..TEXTURE_SLOT_COUNT-1; F3 rgb or F4 rgba of a linear / repeat sample
		PASS_THROUGH, // catalogue only (Nodes/*.meta `op: PASS_THROUGH`): output = input 0, an unlinked input becomes an editable parameter; never an IR instruction
		COUNT,
	};

	// Texture slots per material: Texture2D + SamplerState pairs in fragment set 2 (t0..t3, s0..s3, space2), the renderer's
	// layout (Source/Render/MaterialProgram.h, MATERIAL_TEXTURE_SLOT_COUNT). An empty slot reads white.
	inline constexpr u32 TEXTURE_SLOT_COUNT = 4;

	// The operation with the most arguments besides SURFACE.
	inline constexpr u32 REMAP_ARGUMENT_COUNT = 5;

	enum class Attribute : u8
	{
		UV, // F2
		NORMAL, // F3, world space, normalised
		POSITION, // F3, world space
		VIEW_DIRECTION, // F3, surface to camera, normalised
		COUNT,
	};

	enum class Builtin : u8
	{
		CHECKER, // (uv F2, scale F1) -> F3   procedural checker, 0.2 / 0.8
		FRESNEL_SCHLICK, // (ior F1, normal F3, view F3) -> F1
		COUNT,
	};

	// OpenPBR metallic-roughness subset, in the order of the SURFACE op's arguments and of MaterialSurface fields.
	enum class SurfaceField : u8
	{
		BASE_COLOR,
		BASE_METALNESS,
		SPECULAR_ROUGHNESS,
		SPECULAR_IOR,
		EMISSION_COLOR,
		GEOMETRY_NORMAL, // a zero vector means "use the interpolated normal"
		GEOMETRY_OPACITY,
		COUNT,
	};
	inline constexpr u32 SURFACE_FIELD_COUNT = static_cast<u32>(SurfaceField::COUNT);

	inline constexpr u32 INVALID_VALUE = 0xffffffffu;

	struct Vec4
	{
		f32 x = 0.0f;
		f32 y = 0.0f;
		f32 z = 0.0f;
		f32 w = 0.0f;
	};

	// Where an instruction came from: a node and one of its sockets (input slot for defaults, output slot otherwise).
	struct SourceRef
	{
		graph::NodeHandle m_Node{};
		// 1: m_Slot is an output slot, 0: an input slot (an unlinked input's default)
		u8 m_IsOutput = 1;
		u8 m_Slot = 0;
	};

	struct IR
	{
		// One row per instruction (= SSA value).
		std::vector<Op> m_Op;
		std::vector<ValueType> m_Type;
		std::vector<u32> m_ArgumentBegin; // into m_Arguments
		std::vector<u8> m_ArgumentCount;
		// CONST index, PARAM slot, ATTR, EXTRACT component, CALL builtin, TEXTURE slot
		std::vector<u32> m_Immediate;
		std::vector<SourceRef> m_Source;

		std::vector<u32> m_Arguments; // operand value ids
		std::vector<Vec4> m_Constants; // CONST values
		// PARAM defaults (the initial constant-buffer contents), by slot
		std::vector<Vec4> m_Parameters;
		std::vector<SourceRef> m_ParameterSource; // which node input each slot edits

		u32 Count() const
		{
			return static_cast<u32>(m_Op.size());
		}
	};

	// ---- the material constant block: what the generated HLSL reads as float4 g_MaterialParams[rows]. Parameter values stay
	// one Vec4 per slot on the CPU; in the block each slot takes only the components its type has.
	inline constexpr u32 PARAMETER_ROW_FLOATS = 4; // one 16-byte constant-buffer row
	// the rows of the renderer's uniform block (4096 bytes, render::vulkan::UNIFORM_SECTION_BYTES and SDL GPU's)
	inline constexpr u32 MAX_PARAMETER_ROWS = 256;

	struct ParameterPlace
	{
		u32 m_FirstFloat = 0; // row * PARAMETER_ROW_FLOATS + first component
		u32 m_ComponentCount = PARAMETER_ROW_FLOATS;
	};

	// MEMORY: PlaceParameters and PackParameterBlock fill a core::Array of the caller, so every byte comes from the
	// allocator that array was made with (for example a core::ScratchScope's, or core::GetPersistentAllocator); false =
	// out of memory, the array keeps its contents. The forms that return a std::vector use the global heap.
	// One place per slot of ir.m_Parameters, in slot order. A value never crosses a row (the constant-buffer rule), so it
	// starts a new row when the rest of the current one is too small. A slot no instruction reads keeps a whole row.
	[[nodiscard]] bool PlaceParameters(const IR& ir, core::Array<ParameterPlace>& places);

	// Into a vector the caller keeps: its memory is reused (Editor/MaterialDocument.cpp, once per recompile).
	void PlaceParameters(const IR& ir, std::vector<ParameterPlace>& places);

	std::vector<ParameterPlace> PlaceParameters(const IR& ir);

	// at least 1: HLSL has no zero-size arrays
	u32 ParameterRowCount(std::span<const ParameterPlace> places);

	// Copies the components the slot has into the block; the neighbours in the row stay. A block too small for the place is
	// left alone.
	void WriteParameter(std::span<f32> block, ParameterPlace place, const Vec4& value);

	// components the slot does not have read 0
	Vec4 ReadParameter(std::span<const f32> block, ParameterPlace place);

	// The whole block, ParameterRowCount rows; `values` holds one entry per place.
	[[nodiscard]] bool PackParameterBlock
	(
		std::span<const ParameterPlace> places,
		std::span<const Vec4> values,
		core::Array<f32>& block
	);

	std::vector<f32> PackParameterBlock(const std::vector<ParameterPlace>& places, const std::vector<Vec4>& values);

	// Empties every column and keeps its memory: an IR reused across compiles stops allocating once its capacities have
	// settled (Lower starts with it).
	void ClearIR(IR& ir);

	// Exchanges the columns of two IRs. Unlike std::swap it builds no temporary IR, which in a build with checked iterators
	// (MSVC Debug) allocates one bookkeeping block per column.
	void SwapIR(IR& first, IR& second);

	// `value` and `index` must identify an existing instruction and one of its arguments.
	u32 Argument(const IR& ir, u32 value, u32 index);

	u32 ComponentCount(ValueType type); // F1..F4 -> 1..4, SURFACE -> 0

	// Returns "?" for an out-of-range operation.
	const char* OpKeyword(Op op);

	// `type` must be a valid ValueType.
	const char* ValueTypeName(ValueType type);

	// Appends one instruction; returns its value id.
	u32 AppendInstruction(IR& ir, Op op, ValueType type, std::initializer_list<u32> arguments, u32 immediate, SourceRef source);

	// Appends an instruction and returns its value ID; argumentCount is stored in 8 bits, so it must be at most 255.
	u32 EmitArgs(IR& ir, Op op, ValueType type, const u32* arguments, u32 argumentCount, u32 immediate, SourceRef source);

	// Stable text form (golden tests, the term inspector's "show IR"): one line per instruction,
	// `%3 = mul f3 %1 %2 ; node 4 out 0`.
	std::string DumpIR(const IR& ir);
} // namespace material
